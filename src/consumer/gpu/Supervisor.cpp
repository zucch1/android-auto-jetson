// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/Supervisor.hpp>

namespace aa::consumer::gpu {

std::string_view stall_name(StallKind kind) noexcept {
    switch (kind) {
    case StallKind::decoder_call: return "decoder_call_blocked";
    case StallKind::render_progress: return "renderer_blocked";
    case StallKind::fence_unsignalled: return "fence_unsignalled";
    case StallKind::detach: return "detach_blocked";
    }
    return "unknown";
}

namespace {
std::size_t slot(StallKind kind) { return static_cast<std::size_t>(kind); }
// Only render progress waits while hidden or paused. A detach is expected to
// complete regardless, so it stays watched (§9: a blocked detach faults).
bool pausable(StallKind kind) { return kind == StallKind::render_progress; }
} // namespace

ProgressWatchdog::ProgressWatchdog(std::chrono::milliseconds limit) : limit_(limit) {}

void ProgressWatchdog::expect(StallKind kind, Clock::time_point now) {
    auto& since = since_.at(slot(kind));
    if (!since) {
        since = now;
    }
}

void ProgressWatchdog::progressed(StallKind kind, Clock::time_point now) {
    auto& since = since_.at(slot(kind));
    if (since) {
        since = now;
    }
}

void ProgressWatchdog::satisfied(StallKind kind) { since_.at(slot(kind)).reset(); }

void ProgressWatchdog::set_paused(bool paused, Clock::time_point now) {
    if (paused_ && !paused) {
        // Resuming restarts the clock of what pausing suspended.
        for (std::size_t index = 0; index < kStallKinds; ++index) {
            if (pausable(static_cast<StallKind>(index)) && since_.at(index)) {
                since_.at(index) = now;
            }
        }
    }
    paused_ = paused;
}

std::optional<StallKind> ProgressWatchdog::check(Clock::time_point now) const {
    std::optional<StallKind> oldest;
    std::optional<Clock::time_point> oldest_since;
    for (std::size_t index = 0; index < kStallKinds; ++index) {
        const auto kind = static_cast<StallKind>(index);
        const auto& since = since_.at(index);
        if (!since || (paused_ && pausable(kind)) || now - *since < limit_) {
            continue;
        }
        if (!oldest_since || *since < *oldest_since) {
            oldest = kind;
            oldest_since = since;
        }
    }
    return oldest;
}

GpuPathSupervisor::GpuPathSupervisor(Budget budget) : budget_(budget) {}

std::optional<Refusal> GpuPathSupervisor::admit_pool(std::uint64_t capture_generation, std::uint64_t bytes) {
    if (restart_required_) {
        return Refusal{GpuRefusal::restart_required, "restart_pending"};
    }
    if (pools_.count(capture_generation) != 0) {
        return Refusal{GpuRefusal::generation_faulted, "generation_reused"};
    }
    if (pools_.size() >= budget_.max_live_pools) {
        return Refusal{GpuRefusal::restart_required, "live_pool_budget"};
    }
    std::uint64_t live = 0;
    for (const auto& [generation, pool] : pools_) {
        live += pool.bytes;
    }
    if (bytes > budget_.max_live_bytes || live > budget_.max_live_bytes - bytes) {
        return Refusal{GpuRefusal::restart_required, "live_byte_budget"};
    }
    pools_.emplace(capture_generation, Live{bytes, false});
    return std::nullopt;
}

std::optional<Refusal> GpuPathSupervisor::resize_pool(std::uint64_t capture_generation, std::uint64_t bytes) {
    const auto found = pools_.find(capture_generation);
    if (found == pools_.end()) {
        return Refusal{GpuRefusal::generation_faulted, "generation_not_reserved"};
    }
    std::uint64_t others = 0;
    for (const auto& [generation, pool] : pools_) {
        others += generation == capture_generation ? 0 : pool.bytes;
    }
    if (bytes > budget_.max_live_bytes || others > budget_.max_live_bytes - bytes) {
        return Refusal{GpuRefusal::restart_required, "live_byte_budget"};
    }
    found->second.bytes = bytes;
    return std::nullopt;
}

void GpuPathSupervisor::pool_reclaimed(std::uint64_t capture_generation) { pools_.erase(capture_generation); }

std::optional<Refusal> GpuPathSupervisor::report_fault(std::uint64_t capture_generation, Refusal cause) {
    const auto found = pools_.find(capture_generation);
    if (found == pools_.end() || found->second.faulted) {
        return std::nullopt; // not live, or this episode already issued its fault
    }
    bool other_faulted = false;
    for (const auto& [generation, pool] : pools_) {
        other_faulted = other_faulted || (generation != capture_generation && pool.faulted);
    }
    found->second.faulted = true;
    ++faults_issued_;
    if (other_faulted || restart_required_) {
        restart_required_ = true;
        return Refusal{GpuRefusal::restart_required, "second_fault:" + cause.cause};
    }
    return cause;
}

void GpuPathSupervisor::teardown_overdue() { restart_required_ = true; }

} // namespace aa::consumer::gpu
