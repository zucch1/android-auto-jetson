// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/CallWatchdog.hpp>

#include <cerrno>
#include <utility>

namespace aa::consumer::gpu {

CallWatchdog::CallWatchdog(OnStall on_stall, std::chrono::milliseconds limit)
    : on_stall_(std::move(on_stall)), limit_(limit), thread_([this](std::stop_token stop) { run(stop); }) {}

CallWatchdog::~CallWatchdog() {
    thread_.request_stop();
    changed_.notify_all();
}

void CallWatchdog::set_limit(std::chrono::milliseconds limit) {
    const std::lock_guard lock{mutex_};
    limit_ = limit;
}

bool CallWatchdog::stalled() const {
    const std::lock_guard lock{mutex_};
    return stalled_;
}

CallWatchdog::Scope::Scope(CallWatchdog& watchdog, const char* call) : watchdog_(watchdog) {
    const std::lock_guard lock{watchdog_.mutex_};
    if (watchdog_.depth_++ == 0) {
        watchdog_.entered_ = std::chrono::steady_clock::now();
        watchdog_.active_limit_ = watchdog_.limit_;
        watchdog_.call_ = call;
        watchdog_.changed_.notify_all();
    }
}

CallWatchdog::Scope::~Scope() {
    const std::lock_guard lock{watchdog_.mutex_};
    if (--watchdog_.depth_ == 0) {
        watchdog_.call_.clear();
    }
}

void CallWatchdog::run(const std::stop_token& stop) {
    std::unique_lock lock{mutex_};
    while (!stop.stop_requested()) {
        if (depth_ == 0 || stalled_) {
            changed_.wait(lock, stop, [this] { return depth_ != 0 && !stalled_; });
            continue;
        }
        if (std::chrono::steady_clock::now() - entered_ >= active_limit_) {
            stalled_ = true; // §9: one typed fault per episode
            const std::string call = call_;
            lock.unlock();
            on_stall_(call);
            lock.lock();
            continue;
        }
        changed_.wait_for(lock, stop, std::chrono::milliseconds{5}, [] { return false; });
    }
}

WatchedDevice::WatchedDevice(std::shared_ptr<V4l2Device> device, std::shared_ptr<CallWatchdog> watchdog)
    : device_(std::move(device)), watchdog_(std::move(watchdog)) {}

bool WatchedDevice::given_up() const { return watchdog_->stalled(); }

namespace {
bool refused_after_stall(const CallWatchdog& watchdog) {
    if (!watchdog.stalled()) {
        return false;
    }
    errno = ENODEV;
    return true;
}
} // namespace

int WatchedDevice::open(const char* path, int flags) {
    if (refused_after_stall(*watchdog_)) {
        return -1;
    }
    const CallWatchdog::Scope scope{*watchdog_, "v4l2_open"};
    return device_->open(path, flags);
}

int WatchedDevice::close(int fd) {
    if (refused_after_stall(*watchdog_)) {
        return -1;
    }
    const CallWatchdog::Scope scope{*watchdog_, "v4l2_close"};
    return device_->close(fd);
}

int WatchedDevice::ioctl(int fd, unsigned long request, void* argument) {
    if (refused_after_stall(*watchdog_)) {
        return -1;
    }
    const CallWatchdog::Scope scope{*watchdog_, "v4l2_ioctl"};
    return device_->ioctl(fd, request, argument);
}

} // namespace aa::consumer::gpu
