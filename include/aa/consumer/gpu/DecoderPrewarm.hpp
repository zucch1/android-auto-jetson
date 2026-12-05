// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/V4l2Device.hpp>

#include <chrono>
#include <functional>
#include <stop_token>

namespace aa::consumer::gpu {

inline constexpr std::chrono::milliseconds kDecoderPrewarmWait{3000};

// Tracks real decoder handles and runs a separate throwaway open when idle.
class DecoderPrewarm final : public V4l2Device {
    struct State;

public:
    enum class Trigger { startup, session };
    enum class Wait { none, finished, timed_out, skipped, interrupted, session_deadline };
    using Log = std::function<void(std::string)>;

    DecoderPrewarm(std::shared_ptr<V4l2Device> device, std::string path,
                   std::chrono::milliseconds wait_limit = kDecoderPrewarmWait);
    // Set before publishing the runtime. The callback must enqueue without
    // waiting for its sink and remain safe after the display shuts down.
    void set_log(Log log);
    bool start(Trigger trigger) noexcept; // true if a worker was launched

    // Prevents a new pre-warm from starting between the wait and the real open.
    class Opening final {
    public:
        explicit Opening(const DecoderPrewarm* prewarm);
        ~Opening();
        Opening(const Opening&) = delete;
        Opening& operator=(const Opening&) = delete;
        [[nodiscard]] Wait wait(std::stop_token changed,
                                std::chrono::steady_clock::time_point session_deadline =
                                    std::chrono::steady_clock::time_point::max()) const;

    private:
        const DecoderPrewarm* prewarm_;
        const std::chrono::steady_clock::time_point deadline_;
    };

    int open(const char* path, int flags) override;
    int close(int fd) override;
    int ioctl(int fd, unsigned long request, void* argument) override;
    bool given_up() const override;

private:
    const std::shared_ptr<V4l2Device> device_;
    const std::string path_;
    const std::chrono::milliseconds wait_limit_;
    const std::shared_ptr<State> state_;
    Log log_;
};

} // namespace aa::consumer::gpu
