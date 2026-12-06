// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/VideoPath.hpp>

#include <memory>
#include <optional>
#include <string>

namespace aa::consumer::gpu {

// The three calls route A makes on the decoder node. Production goes through
// libv4l2 (`make_libv4l2_device`); tests use a mock decoder. Calls behave as
// the libc ones do: -1 with errno on failure.
class V4l2Device {
public:
    V4l2Device() = default;
    V4l2Device(const V4l2Device&) = delete;
    V4l2Device& operator=(const V4l2Device&) = delete;
    virtual ~V4l2Device() = default;
    [[nodiscard]] virtual int open(const char* path, int flags) = 0;
    virtual int close(int fd) = 0;
    [[nodiscard]] virtual int ioctl(int fd, unsigned long request, void* argument) = 0;
    // True once a call stalled and the handles are given up (§9): the decoder
    // is not proven stopped, so nothing of it may be released.
    [[nodiscard]] virtual bool given_up() const { return false; }
};

struct V4l2DeviceResult final {
    std::shared_ptr<V4l2Device> device{};
    std::optional<Refusal> refusal{}; // runtime_missing with the cause
    std::string library{};            // the resolved libv4l2 path, for the record (§15)
    const void* library_address{};    // inside that library's mapping (its dynamic section)
};

// libv4l2's public v4l2_open/v4l2_close/v4l2_ioctl, loaded with dlopen of
// "libv4l2.so.0" so no NVIDIA library is a build or link input. On the Jetson
// the loader resolves NVIDIA's libnvv4l2, which loads the decoder plugin.
[[nodiscard]] V4l2DeviceResult make_libv4l2_device();

} // namespace aa::consumer::gpu
