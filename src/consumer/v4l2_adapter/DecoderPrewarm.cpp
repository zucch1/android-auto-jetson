// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/DecoderPrewarm.hpp>

#include <fcntl.h>
#include <linux/videodev2.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace aa::consumer::gpu {
namespace {

using Clock = std::chrono::steady_clock;

struct Outcome {
    const char* result;
    int error{};
};

void log_prewarm(const DecoderPrewarm::Log& log, std::uint64_t worker, DecoderPrewarm::Trigger trigger,
                 Clock::time_point started, Outcome outcome) noexcept {
    if (!log) {
        return;
    }
    try {
        const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
        log("{\"event\":\"gpu_decoder_prewarm\",\"worker\":" + std::to_string(worker)
            + ",\"trigger\":\"" + (trigger == DecoderPrewarm::Trigger::startup ? "startup" : "session")
            + "\",\"duration_ms\":" + std::to_string(duration.count()) + ",\"result\":\""
            + outcome.result + "\",\"errno\":" + std::to_string(outcome.error) + "}");
    } catch (...) {
        // Diagnostics are best effort.
    }
}

Outcome warm_decoder(V4l2Device& device, const std::string& path) {
    const int fd = device.open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return {"open_failed", errno};
    }

    const char* result = "ok";
    int error = 0;
    v4l2_capability capability{};
    if (device.ioctl(fd, VIDIOC_QUERYCAP, &capability) != 0) {
        result = "querycap_failed";
        error = errno;
    }
    if (device.close(fd) != 0 && error == 0) {
        result = "close_failed";
        error = errno;
    }
    return {result, error};
}

} // namespace

struct DecoderPrewarm::State {
    enum class Delay { pending, timed_out, skip_reported };
    struct Worker {
        std::uint64_t id;
        Delay delay{Delay::pending};
    };

    std::mutex mutex;
    std::condition_variable_any changed;
    std::uint64_t last_worker{};
    std::optional<Worker> active;
    unsigned busy{}; // real handles and reservations made before opening

    void finished() {
        const std::lock_guard lock{mutex};
        active.reset();
        changed.notify_all();
    }
};

DecoderPrewarm::DecoderPrewarm(std::shared_ptr<V4l2Device> device, std::string path,
                               std::chrono::milliseconds wait_limit)
    : device_(std::move(device)), path_(std::move(path)), wait_limit_(wait_limit), state_(std::make_shared<State>()) {}

void DecoderPrewarm::set_log(Log log) { log_ = std::move(log); }

bool DecoderPrewarm::start(Trigger trigger) noexcept {
    std::uint64_t worker{};
    {
        const std::lock_guard lock{state_->mutex};
        if (state_->busy != 0 || state_->active) {
            return false;
        }
        worker = ++state_->last_worker;
        state_->active = State::Worker{worker};
    }
    const auto started = Clock::now();
    try {
        // The driver call can stall indefinitely. The worker owns everything it
        // uses, so shutdown needs neither a join nor a callback into the display.
        std::thread([state = state_, device = device_, path = path_, log = log_, worker, trigger, started] {
            log_prewarm(log, worker, trigger, started, {"started"});
            Outcome outcome{"worker_failed"};
            try {
                outcome = warm_decoder(*device, path);
            } catch (...) {
            }
            state->finished();
            log_prewarm(log, worker, trigger, started, outcome);
        }).detach();
        return true;
    } catch (...) {
        state_->finished();
        log_prewarm(log_, worker, trigger, started, {"thread_start_failed"});
        return false;
    }
}

DecoderPrewarm::Opening::Opening(const DecoderPrewarm* prewarm)
    : prewarm_(prewarm), deadline_(prewarm ? Clock::now() + prewarm->wait_limit_ : Clock::time_point{}) {
    if (prewarm_) {
        const std::lock_guard lock{prewarm_->state_->mutex};
        ++prewarm_->state_->busy;
    }
}

DecoderPrewarm::Opening::~Opening() {
    if (prewarm_) {
        const std::lock_guard lock{prewarm_->state_->mutex};
        --prewarm_->state_->busy;
    }
}

DecoderPrewarm::Wait DecoderPrewarm::Opening::wait(std::stop_token changed, Clock::time_point session_deadline) const {
    if (!prewarm_) {
        return Wait::none;
    }
    auto& state = *prewarm_->state_;
    std::unique_lock lock{state.mutex};
    if (!state.active) {
        return Wait::none;
    }
    const auto worker = state.active->id;
    const auto still_active = [&state, worker] { return state.active && state.active->id == worker; };
    const auto deadline = std::min(deadline_, session_deadline);
    const bool worker_changed = state.changed.wait_until(lock, changed, deadline, [&] {
        return !still_active() || state.active->delay != State::Delay::pending;
    });
    if (changed.stop_requested()) {
        return Wait::interrupted;
    }
    if (!worker_changed) {
        if (session_deadline <= deadline_) {
            return Wait::session_deadline;
        }
        // Release any other waiters on this worker and skip future waits
        // until a new worker starts.
        state.active->delay = State::Delay::timed_out;
        state.changed.notify_all();
        return Wait::timed_out;
    }
    if (!still_active()) {
        return Wait::finished;
    }
    if (state.active->delay == State::Delay::timed_out) {
        state.active->delay = State::Delay::skip_reported;
        return Wait::skipped;
    }
    return Wait::none;
}

int DecoderPrewarm::open(const char* path, int flags) {
    {
        const std::lock_guard lock{state_->mutex};
        ++state_->busy;
    }
    const int fd = device_->open(path, flags);
    if (fd < 0) {
        const int error = errno;
        const std::lock_guard lock{state_->mutex};
        --state_->busy;
        errno = error;
    }
    return fd;
}

int DecoderPrewarm::close(int fd) {
    const int result = device_->close(fd);
    const int error = errno;
    // Linux releases the descriptor even when close reports a late error.
    const std::lock_guard lock{state_->mutex};
    --state_->busy;
    errno = error;
    return result;
}

int DecoderPrewarm::ioctl(int fd, unsigned long request, void* argument) {
    return device_->ioctl(fd, request, argument);
}

bool DecoderPrewarm::given_up() const { return device_->given_up(); }

} // namespace aa::consumer::gpu
