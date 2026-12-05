// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/V4l2Device.hpp>

#include <chrono>
#include <stop_token>

namespace aa::consumer::gpu {

inline constexpr std::chrono::milliseconds kDecoderPrewarmWait{3000};

// Tracks real decoder handles and runs a separate throwaway open when idle.
class DecoderPrewarm final : public V4l2Device {
    struct State;

public:
    enum class Trigger { startup, session };
    enum class Wait { idle, finished, timed_out, stopped };

    DecoderPrewarm(std::shared_ptr<V4l2Device> device, std::string path,
                   std::chrono::milliseconds wait_limit = kDecoderPrewarmWait);
    bool start(Trigger trigger) noexcept; // true if a worker was launched

    // Prevents a new pre-warm from starting between the wait and the real open.
    class Opening final {
    public:
        explicit Opening(const DecoderPrewarm* prewarm);
        ~Opening();
        Opening(const Opening&) = delete;
        Opening& operator=(const Opening&) = delete;
        [[nodiscard]] Wait wait(std::stop_token stop) const;

    private:
        const DecoderPrewarm* prewarm_;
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
};

} // namespace aa::consumer::gpu
