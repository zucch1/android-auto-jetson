// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/DecoderPrewarm.hpp>

#include <fcntl.h>
#include <linux/videodev2.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <utility>

namespace aa::consumer::gpu {
namespace {

using Clock = std::chrono::steady_clock;

void log_prewarm(DecoderPrewarm::Trigger trigger, Clock::time_point started, const char* result, int error = 0) {
    const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    dprintf(STDERR_FILENO, "gpu_decoder_prewarm trigger=%s duration_ms=%lld result=%s errno=%d\n",
            trigger == DecoderPrewarm::Trigger::startup ? "startup" : "session",
            static_cast<long long>(duration.count()), result, error);
}

void warm_decoder(V4l2Device& device, const std::string& path, DecoderPrewarm::Trigger trigger,
                  Clock::time_point started) {
    const int fd = device.open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return log_prewarm(trigger, started, "open_failed", errno);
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
    log_prewarm(trigger, started, result, error);
}

} // namespace

struct DecoderPrewarm::State {
    std::mutex mutex;
    std::condition_variable_any changed;
    bool running{};
    unsigned busy{}; // real handles and reservations made before opening

    void finished() {
        const std::lock_guard lock{mutex};
        running = false;
        changed.notify_all();
    }
};

DecoderPrewarm::DecoderPrewarm(std::shared_ptr<V4l2Device> device, std::string path,
                               std::chrono::milliseconds wait_limit)
    : device_(std::move(device)), path_(std::move(path)), wait_limit_(wait_limit), state_(std::make_shared<State>()) {}

bool DecoderPrewarm::start(Trigger trigger) noexcept {
    {
        const std::lock_guard lock{state_->mutex};
        if (state_->busy != 0 || state_->running) {
            return false;
        }
        state_->running = true;
    }
    const auto started = Clock::now();
    try {
        // The driver call can stall indefinitely. The worker owns everything it
        // uses, so shutdown needs neither a join nor a callback into the display.
        std::thread([state = state_, device = device_, path = path_, trigger, started] {
            log_prewarm(trigger, started, "started");
            try {
                warm_decoder(*device, path, trigger, started);
            } catch (...) {
                log_prewarm(trigger, started, "worker_failed");
            }
            state->finished();
        }).detach();
        return true;
    } catch (...) {
        state_->finished();
        log_prewarm(trigger, started, "thread_start_failed");
        return false;
    }
}

DecoderPrewarm::Opening::Opening(const DecoderPrewarm* prewarm) : prewarm_(prewarm) {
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

DecoderPrewarm::Wait DecoderPrewarm::Opening::wait(std::stop_token stop) const {
    if (!prewarm_) {
        return Wait::idle;
    }
    auto& state = *prewarm_->state_;
    std::unique_lock lock{state.mutex};
    if (!state.running) {
        return Wait::idle;
    }
    if (state.changed.wait_for(lock, stop, prewarm_->wait_limit_, [&state] { return !state.running; })) {
        return Wait::finished;
    }
    return stop.stop_requested() ? Wait::stopped : Wait::timed_out;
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
