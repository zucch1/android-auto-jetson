// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Bounded wireless audio-startup wait loop and supervisor-owned retiring-worker
// lifecycle. Keeps the session control bus and the supervisor-owned
// ManagedVideoBroker responsive while AudioRenderWorker opens its audio route
// on its background thread — AND when startup is cancelled (wired preemption,
// StopProjection, or bus/process exit), moves the still-opening worker out of
// the dispatch path instead of joining its synchronous router open on the
// supervisor thread.
//
// Nothing here waits without a limit for an open that never returns (#520): a
// start fails with `timeout` after the open limit, and at shutdown a worker
// still stuck is abandoned. Its thread uses the worker's memory and the
// process's globals, so that memory is never freed and the process must end
// through finish_process(), which skips destructors of statics.

#include "ManagedVideo.hpp"

#include <aa/audio/AudioRenderWorker.hpp>
#include <aa/core/Result.hpp>
#include <aa/core/Time.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/VideoChannel.hpp>
#include <aa/trust/Store.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace aa::wireless_receiver {

class WirelessAudioLifecycle final {
public:
    WirelessAudioLifecycle() = default;
    ~WirelessAudioLifecycle() { drain_all(); }

    // How long shutdown waits for a stuck worker before abandoning it.
    static constexpr std::chrono::milliseconds kDrainLimit{2'000};
    WirelessAudioLifecycle(const WirelessAudioLifecycle&) = delete;
    WirelessAudioLifecycle& operator=(const WirelessAudioLifecycle&) = delete;

    // Stop an opening worker and park it off the supervisor dispatch path so
    // cancellation never blocks in thread::join() while AudioRouter::open runs.
    void retire(std::unique_ptr<audio::AudioRenderWorker> worker) {
        if (!worker) return;
        worker->stop();
        if (worker->thread_exited()) {
            worker.reset();
            return;
        }
        retiring_.push_back(std::move(worker));
    }

    // Reap any retired workers whose background threads have already exited.
    void reap() {
        retiring_.erase(
            std::remove_if(retiring_.begin(), retiring_.end(),
                           [](const std::unique_ptr<audio::AudioRenderWorker>& worker) {
                               return !worker || worker->thread_exited();
                           }),
            retiring_.end());
    }

    // Bounded wait for the oldest retiring worker to exit, then reap.
    bool wait_one_for(std::chrono::milliseconds timeout) {
        reap();
        if (retiring_.empty()) return true;
        const bool exited = retiring_.front()->wait_exited_for(timeout);
        if (exited) reap();
        return retiring_.empty();
    }

    [[nodiscard]] bool has_retiring() const noexcept { return !retiring_.empty(); }
    [[nodiscard]] std::size_t retiring_count() const noexcept { return retiring_.size(); }

    void drain_all(std::chrono::milliseconds limit = kDrainLimit) {
        const auto until = std::chrono::steady_clock::now() + limit;
        for (auto& worker : retiring_) worker->stop();
        for (auto& worker : retiring_) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(
                until - std::chrono::steady_clock::now());
            if (!worker->wait_exited_for(left)) abandoned().push_back(std::move(worker));
        }
        retiring_.clear();
    }

    // Threads this process can neither end nor join.
    [[nodiscard]] static bool has_abandoned() { return !abandoned().empty(); }

private:
    // Leaked on purpose, so no destructor ever joins them.
    static std::vector<std::unique_ptr<audio::AudioRenderWorker>>& abandoned() {
        static auto* workers = new std::vector<std::unique_ptr<audio::AudioRenderWorker>>;
        return *workers;
    }

    std::vector<std::unique_ptr<audio::AudioRenderWorker>> retiring_{};
};

// Parks the projection's worker when the projection ends, however it ends.
struct RetireAudioAtEnd final {
    WirelessAudioLifecycle& lifecycle;
    std::unique_ptr<audio::AudioRenderWorker>& worker;
    RetireAudioAtEnd(WirelessAudioLifecycle& owner, std::unique_ptr<audio::AudioRenderWorker>& held)
        : lifecycle(owner), worker(held) {}
    RetireAudioAtEnd(const RetireAudioAtEnd&) = delete;
    RetireAudioAtEnd& operator=(const RetireAudioAtEnd&) = delete;
    ~RetireAudioAtEnd() { lifecycle.retire(std::move(worker)); }
};

// The last step of main(), once the log is finished. Returns the exit status,
// or ends the process here when an abandoned audio thread is still running:
// returning from main() would destroy the statics that thread uses.
[[nodiscard]] inline int finish_process(int status) {
    if (WirelessAudioLifecycle::has_abandoned()) {
        std::fputs("aa-wireless-receiver: the sound output never finished opening; "
                   "ending the process without it\n", stderr);
        std::_Exit(status);
    }
    return status;
}

// `opened` without `worker`: the open did not finish within the limit.
struct WirelessAudioStartupResult final {
    std::unique_ptr<audio::AudioRenderWorker> worker{};
    std::optional<core::Result<void>> opened{};
    std::optional<Error> bus_error{};
    bool stopped{false};
};

inline WirelessAudioStartupResult start_wireless_audio_ready(
    WirelessAudioLifecycle& lifecycle,
    const std::function<std::unique_ptr<audio::AudioRenderWorker>()>& make_worker,
    const std::function<core::Result<void>(core::Milliseconds)>& bus_cycle,
    const std::function<ipc::StateSnapshot()>& bus_state,
    ipc::VideoServer& video,
    ManagedVideoBroker* managed_video,
    const std::function<bool(ipc::StateSnapshot, const std::optional<trust::TransportIdentity>&)>&
        keep_running,
    std::chrono::steady_clock::time_point deadline,
    const std::atomic<bool>& running_flag,
    std::chrono::milliseconds open_limit = audio::AudioRenderWorker::kDefaultOpenLimit) {
    const auto compute_slice = [&](std::chrono::steady_clock::time_point now) {
        const auto slice_cap =
            (managed_video != nullptr) ? std::chrono::milliseconds{5}
                                       : std::chrono::milliseconds{10};
        auto slice = slice_cap;
        if (deadline != std::chrono::steady_clock::time_point::max()) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            slice = std::clamp(remaining, std::chrono::milliseconds{1}, slice_cap);
        }
        return slice;
    };

    const auto pump_control_and_video = [&]() -> std::optional<WirelessAudioStartupResult> {
        if (bus_cycle) {
            if (auto step = bus_cycle(core::Milliseconds{0}); !step) {
                return WirelessAudioStartupResult{nullptr, std::nullopt, step.error(), true};
            }
        }
        if (!running_flag.load() || std::chrono::steady_clock::now() >= deadline) {
            return WirelessAudioStartupResult{nullptr, std::nullopt, std::nullopt, true};
        }
        if (keep_running && bus_state) {
            if (!keep_running(bus_state(), std::nullopt)) {
                return WirelessAudioStartupResult{nullptr, std::nullopt, std::nullopt, true};
            }
        }
        if (managed_video != nullptr) {
            (void)managed_video->poll(video);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return WirelessAudioStartupResult{nullptr, std::nullopt, std::nullopt, true};
        }
        return std::nullopt;
    };

    // Wait non-blockingly for any previously retired opening worker to exit
    // before opening another audio route so two opens never overlap on the
    // audio device, while keeping bus and video broker dispatch responsive.
    const auto open_timeout = [] {
        return WirelessAudioStartupResult{nullptr, Error{ErrorCode::timeout}, std::nullopt, false};
    };
    // One budget for the old worker and the new open together.
    const auto open_until = std::chrono::steady_clock::now() + open_limit;
    while (lifecycle.has_retiring()) {
        lifecycle.reap();
        if (!lifecycle.has_retiring()) break;
        if (std::chrono::steady_clock::now() >= open_until) return open_timeout();
        if (auto stop = pump_control_and_video()) {
            return std::move(*stop);
        }
        (void)lifecycle.wait_one_for(compute_slice(std::chrono::steady_clock::now()));
    }

    auto worker = make_worker();
    if (!worker) {
        return {nullptr, Error{ErrorCode::internal}, std::nullopt, false};
    }

    for (;;) {
        if (auto ready = worker->wait_ready_for(std::chrono::milliseconds{0})) {
            return {std::move(worker), std::move(ready), std::nullopt, false};
        }
        if (auto stop = pump_control_and_video()) {
            lifecycle.retire(std::move(worker));
            return std::move(*stop);
        }
        if (std::chrono::steady_clock::now() >= open_until) {
            lifecycle.retire(std::move(worker));
            return open_timeout();
        }
        if (auto ready = worker->wait_ready_for(compute_slice(std::chrono::steady_clock::now()))) {
            return {std::move(worker), std::move(ready), std::nullopt, false};
        }
    }
}

} // namespace aa::wireless_receiver
