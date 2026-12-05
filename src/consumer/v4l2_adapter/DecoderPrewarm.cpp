// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/DecoderPrewarm.hpp>
#include <aa/ipc/VideoSocket.hpp>

#include <fcntl.h>
#include <linux/videodev2.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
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
    v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    format.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    format.fmt.pix_mp.num_planes = 1;
    format.fmt.pix_mp.plane_fmt[0].sizeimage = static_cast<std::uint32_t>(ipc::kMaxAccessUnitBytes);
    if (device.ioctl(fd, VIDIOC_QUERYCAP, &capability) != 0) {
        result = "querycap_failed";
        error = errno;
    } else if (device.ioctl(fd, VIDIOC_S_FMT, &format) != 0) {
        result = "set_format_failed";
        error = errno;
    }
    if (device.close(fd) != 0 && error == 0) {
        result = "close_failed";
        error = errno;
    }
    log_prewarm(trigger, started, result, error);
}

} // namespace

DecoderPrewarm::DecoderPrewarm(std::shared_ptr<V4l2Device> device, std::string path, LoadDevice startup_loader)
    : device_(std::move(device)), path_(std::move(path)), startup_loader_(startup_loader) {}

bool DecoderPrewarm::start(Trigger trigger) noexcept {
    if (handles_.load() != 0 || running_->exchange(true)) {
        return false;
    }
    const auto started = Clock::now();
    try {
        const auto load = trigger == Trigger::startup ? startup_loader_ : nullptr;
        // The driver call can stall indefinitely. The worker owns everything it
        // uses, so shutdown needs neither a join nor a callback into the display.
        std::thread([running = running_, device = device_, path = path_, load, trigger, started] {
            try {
                auto backend = load != nullptr ? load().device : device;
                if (backend) {
                    warm_decoder(*backend, path, trigger, started);
                } else {
                    log_prewarm(trigger, started, "load_failed");
                }
            } catch (...) {
                log_prewarm(trigger, started, "worker_failed");
            }
            running->store(false);
        }).detach();
        return true;
    } catch (...) {
        running_->store(false);
        log_prewarm(trigger, started, "thread_start_failed");
        return false;
    }
}

int DecoderPrewarm::open(const char* path, int flags) {
    ++handles_;
    const int fd = device_->open(path, flags);
    if (fd < 0) {
        --handles_;
    }
    return fd;
}

int DecoderPrewarm::close(int fd) {
    const int result = device_->close(fd);
    if (result == 0) {
        --handles_;
    }
    return result;
}

int DecoderPrewarm::ioctl(int fd, unsigned long request, void* argument) {
    return device_->ioctl(fd, request, argument);
}

bool DecoderPrewarm::given_up() const { return device_->given_up(); }

} // namespace aa::consumer::gpu
