// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/V4l2Device.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace aa::consumer::gpu {

// #297 F2: an independent thread that bounds every backend call of the decode
// owner. A call still running at its limit is a `decoder_call_blocked` stall
// (§9): the handler runs once, on the watchdog thread, and must not wait on the
// blocked caller or on any lock it may hold across the call.
class CallWatchdog final {
public:
    using OnStall = std::function<void(const std::string& call)>;

    explicit CallWatchdog(OnStall on_stall, std::chrono::milliseconds limit = std::chrono::milliseconds{500});
    ~CallWatchdog(); // never waits for the watched caller
    CallWatchdog(const CallWatchdog&) = delete;
    CallWatchdog& operator=(const CallWatchdog&) = delete;

    // The limit of calls entered from now on.
    void set_limit(std::chrono::milliseconds limit);
    [[nodiscard]] bool stalled() const;

    // Marks one backend call from construction to destruction. Calls nest
    // (the outermost one is timed).
    class Scope final {
    public:
        Scope(CallWatchdog& watchdog, const char* call);
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        CallWatchdog& watchdog_;
    };

private:
    void run(const std::stop_token& stop);

    const OnStall on_stall_;
    mutable std::mutex mutex_;
    std::condition_variable_any changed_;
    std::chrono::milliseconds limit_;
    std::chrono::milliseconds active_limit_{};
    std::chrono::steady_clock::time_point entered_{};
    std::string call_{};
    unsigned depth_{};
    bool stalled_{};
    std::jthread thread_;
};

// Every device call watched. After a stall nothing more reaches the device: the
// call that stalled may return late, and its caller must not queue, dequeue or
// close anything on a handle already given up (-1, ENODEV).
class WatchedDevice final : public V4l2Device {
public:
    WatchedDevice(std::shared_ptr<V4l2Device> device, std::shared_ptr<CallWatchdog> watchdog);
    [[nodiscard]] int open(const char* path, int flags) override;
    int close(int fd) override;
    [[nodiscard]] int ioctl(int fd, unsigned long request, void* argument) override;
    [[nodiscard]] bool given_up() const override;

private:
    const std::shared_ptr<V4l2Device> device_;
    const std::shared_ptr<CallWatchdog> watchdog_;
};

} // namespace aa::consumer::gpu
