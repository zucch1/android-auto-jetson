// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/V4l2Device.hpp>

#include <atomic>

namespace aa::consumer::gpu {

// Tracks real decoder handles and runs a separate throwaway open when idle.
// The real device calls never synchronize with the pre-warm worker.
class DecoderPrewarm final : public V4l2Device {
public:
    enum class Trigger { startup, session };
    using LoadDevice = V4l2DeviceResult (*)();

    DecoderPrewarm(std::shared_ptr<V4l2Device> device, std::string path, LoadDevice startup_loader = nullptr);
    bool start(Trigger trigger) noexcept; // true if a worker was launched

    int open(const char* path, int flags) override;
    int close(int fd) override;
    int ioctl(int fd, unsigned long request, void* argument) override;
    bool given_up() const override;

private:
    const std::shared_ptr<V4l2Device> device_;
    const std::string path_;
    const LoadDevice startup_loader_;
    const std::shared_ptr<std::atomic_bool> running_{std::make_shared<std::atomic_bool>(false)};
    std::atomic_uint handles_{0}; // includes real opens and closes in flight
};

} // namespace aa::consumer::gpu
