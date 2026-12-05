// SPDX-License-Identifier: GPL-3.0-or-later
// A decoded zero-copy picture on its way to the presenter (docs/gpu-video.md
// §2, §11): the AU's identity and a lease the presenter takes exactly once.
#pragma once

#include <aa/consumer/gpu/FrameLease.hpp>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace aa::consumer::gpu {

// A published frame's lease. The presenter takes it exactly once; a slot
// dropped untaken returns the unused buffer to the decoder (§4).
class PictureSlot final {
public:
    explicit PictureSlot(FrameLease lease) : frame_(lease.frame()), lease_(std::move(lease)) {}
    [[nodiscard]] std::optional<FrameLease> take() {
        const std::lock_guard lock{mutex_};
        std::optional<FrameLease> lease;
        if (lease_) {
            lease.emplace(std::move(*lease_));
            lease_.reset();
        }
        return lease;
    }
    [[nodiscard]] const GpuFrame& frame() const noexcept { return frame_; }

private:
    const GpuFrame frame_;
    std::mutex mutex_;
    std::optional<FrameLease> lease_;
};

struct ZeroCopyPicture final {
    std::uint64_t frame{}; // the AU's channel identity (§11)
    std::uint64_t sequence{};
    std::uint64_t timestamp_ns{};
    std::uint16_t width{}; // visible
    std::uint16_t height{};
    std::uint8_t fps{30};
    std::uint64_t stream_id{};
    std::uint64_t capture_generation{};
    std::uint64_t submitted_ns{}; // QBUF of the AU
    std::uint64_t decoded_ns{};   // DQBUF of the picture
    std::shared_ptr<PictureSlot> slot{};
};

} // namespace aa::consumer::gpu
