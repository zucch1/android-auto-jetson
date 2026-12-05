// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/ZeroCopySession.hpp>

#include <aa/consumer/gpu/Bitstream.hpp>

#include <unistd.h>

#include <algorithm>
#include <utility>

namespace aa::consumer::gpu {

std::optional<FrameLease> PictureSlot::take() {
    const std::lock_guard lock{mutex_};
    std::optional<FrameLease> lease;
    if (lease_) {
        lease.emplace(std::move(*lease_));
        lease_.reset();
    }
    return lease;
}

GpuPathState::GpuPathState(GpuPathSupervisor::Budget budget) : supervisor_(budget) {}

GpuPathState::~GpuPathState() {
    static_cast<void>(join_retired(std::chrono::milliseconds{0}));
    for (Owner& owner : owners_) {
        owner.thread.detach(); // blocked in the backend: process exit ends it
    }
}

const std::shared_ptr<GpuPathState>& GpuPathState::process() {
    static const std::shared_ptr<GpuPathState> state = std::make_shared<GpuPathState>();
    return state;
}

std::optional<Refusal> GpuPathState::admit_pool(std::uint64_t capture_generation, std::uint64_t bytes) {
    const std::lock_guard lock{mutex_};
    return supervisor_.admit_pool(capture_generation, bytes);
}

std::optional<Refusal> GpuPathState::resize_pool(std::uint64_t capture_generation, std::uint64_t bytes) {
    const std::lock_guard lock{mutex_};
    return supervisor_.resize_pool(capture_generation, bytes);
}

void GpuPathState::pool_reclaimed(std::uint64_t capture_generation) {
    const std::lock_guard lock{mutex_};
    supervisor_.pool_reclaimed(capture_generation);
}

std::optional<Refusal> GpuPathState::report_fault(std::uint64_t capture_generation, Refusal cause) {
    const std::lock_guard lock{mutex_};
    return supervisor_.report_fault(capture_generation, std::move(cause));
}

void GpuPathState::teardown_overdue() {
    const std::lock_guard lock{mutex_};
    supervisor_.teardown_overdue();
}

std::uint32_t GpuPathState::live_pools() const {
    const std::lock_guard lock{mutex_};
    return supervisor_.live_pools();
}

bool GpuPathState::restart_required() const {
    const std::lock_guard lock{mutex_};
    return supervisor_.restart_required();
}

void GpuPathState::adopt(std::thread owner, std::function<bool(std::chrono::steady_clock::time_point)> finished_by) {
    static_cast<void>(join_retired(std::chrono::milliseconds{0}));
    const std::lock_guard lock{mutex_};
    owners_.push_back(Owner{std::move(owner), std::move(finished_by)});
}

std::size_t GpuPathState::join_retired(std::chrono::milliseconds budget) {
    std::vector<Owner> owners;
    {
        const std::lock_guard lock{mutex_};
        owners.swap(owners_);
    }
    const auto deadline = std::chrono::steady_clock::now() + budget;
    std::vector<Owner> running;
    for (Owner& owner : owners) {
        if (owner.finished_by(deadline)) {
            owner.thread.join();
        } else {
            running.push_back(std::move(owner));
        }
    }
    const std::lock_guard lock{mutex_};
    for (Owner& owner : running) {
        owners_.push_back(std::move(owner));
    }
    return owners_.size();
}

void GpuPathState::keep_forever(std::shared_ptr<void> resource) {
    const std::lock_guard lock{mutex_};
    kept_.push_back(std::move(resource));
}

std::optional<Refusal> check_zero_copy(const ZeroCopyRuntime& runtime, const protocol::VideoProfile& profile) {
    const auto missing = [](const char* cause) { return Refusal{GpuRefusal::runtime_missing, cause}; };
    const auto& state = runtime.state ? runtime.state : GpuPathState::process();
    if (!runtime.device) {
        return missing("libv4l2");
    }
    if (runtime.device_path.empty() || access(runtime.device_path.c_str(), R_OK | W_OK) != 0) {
        return missing("decoder_device");
    }
    if (!runtime.checker) {
        return missing("egl_known_frame_checker");
    }
    if (runtime.platform.egl_vendor.empty() || runtime.platform.egl_version.empty()) {
        return missing("egl");
    }
    if (state->restart_required()) {
        return Refusal{GpuRefusal::restart_required, "restart_pending"};
    }
    if (profile.codec != protocol::VideoCodec::h264 && profile.codec != protocol::VideoCodec::h265) {
        return Refusal{GpuRefusal::codec_unsupported, "codec"};
    }
    // The decoder's coded size is only known at SOURCE_CHANGE; the class is
    // looked up at the 16-aligned profile size here and again on the pool.
    LayoutQuery query;
    query.platform = runtime.platform;
    query.codec = profile.codec;
    query.bit_depth = 8;
    query.coded_width = (std::uint32_t{profile.width} + 15U) / 16U * 16U;
    query.coded_height = (std::uint32_t{profile.height} + 15U) / 16U * 16U;
    const LayoutAllowlist& allowlist = runtime.allowlist ? *runtime.allowlist : LayoutAllowlist::shipped();
    const LayoutLookup lookup = runtime.admission == OpenAdmission::qualification_harness
        ? allowlist.find_for_qualification_harness(query)
        : allowlist.find(query);
    if (lookup.refusal) {
        return lookup.refusal;
    }
    if (find_known_idr(profile.codec, 8, profile.width, profile.height) == nullptr) {
        return Refusal{GpuRefusal::layout_unqualified, "known_idr_unavailable"};
    }
    return std::nullopt;
}

} // namespace aa::consumer::gpu
