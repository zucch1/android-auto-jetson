// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/FrameLease.hpp>
#include <aa/consumer/gpu/VideoPath.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>

namespace aa::consumer::gpu {

// One-slot latest-wins mailbox (§7 "GPU paths", §12). Publishing over a
// pending entry hands the displaced one back to the caller, which returns it
// to the decoder unsampled, and counts it as superseded.
template<class T>
class LatestMailbox final {
public:
    [[nodiscard]] std::optional<T> publish(T value) {
        std::optional<T> displaced = std::move(slot_);
        if (displaced) {
            ++superseded_;
        }
        slot_.emplace(std::move(value));
        return displaced;
    }
    [[nodiscard]] std::optional<T> take() {
        std::optional<T> value = std::move(slot_);
        slot_.reset();
        return value;
    }
    [[nodiscard]] bool pending() const noexcept { return slot_.has_value(); }
    [[nodiscard]] const T* peek() const noexcept { return slot_ ? &*slot_ : nullptr; }
    [[nodiscard]] std::uint64_t superseded() const noexcept { return superseded_; }

private:
    std::optional<T> slot_{};
    std::uint64_t superseded_{};
};

// §9 watchdog: progress is watched wherever work is expected, and a stall is
// classified. Paused or hidden presentation suspends only the render-progress
// expectation: that is not a stall. A detach is watched while hidden too.
enum class StallKind : std::uint8_t { decoder_call, render_progress, fence_unsignalled, detach };
inline constexpr std::size_t kStallKinds = 4;

[[nodiscard]] std::string_view stall_name(StallKind kind) noexcept;

class ProgressWatchdog final {
public:
    explicit ProgressWatchdog(std::chrono::milliseconds limit = std::chrono::milliseconds{500});

    void expect(StallKind kind, Clock::time_point now);    // work of this kind is outstanding
    void progressed(StallKind kind, Clock::time_point now); // progress seen; still expected
    void satisfied(StallKind kind);                         // nothing outstanding of this kind
    void set_paused(bool paused, Clock::time_point now);

    // The oldest expectation without progress for `limit`, if any.
    [[nodiscard]] std::optional<StallKind> check(Clock::time_point now) const;

private:
    std::chrono::milliseconds limit_;
    std::array<std::optional<Clock::time_point>, kStallKinds> since_{};
    bool paused_{};
};

// §9 faults, replacement admission and restart.
// - The first fault stops admission and is issued exactly once (the caller
//   emits it immediately, inside §9's 1 s).
// - A replacement pool is admitted only within the live-pool and byte budget,
//   and not while a faulted pool is unresolved beyond the fault budget.
// - A second fault while an earlier faulted pool is still live, or a teardown
//   past its deadline, gives restart_required: recovery goes to process
//   supervision.
class GpuPathSupervisor final {
public:
    struct Budget {
        std::uint32_t max_live_pools{2};
        std::uint64_t max_live_bytes{256ULL * 1024ULL * 1024ULL};
    };

    explicit GpuPathSupervisor(Budget budget);
    GpuPathSupervisor() : GpuPathSupervisor(Budget{}) {}

    [[nodiscard]] std::optional<Refusal> admit_pool(std::uint64_t capture_generation, std::uint64_t bytes);
    // The bytes of a reserved pool once they are known.
    [[nodiscard]] std::optional<Refusal> resize_pool(std::uint64_t capture_generation, std::uint64_t bytes);
    void pool_reclaimed(std::uint64_t capture_generation);

    // Returns the typed fault to issue now, or nothing when this episode
    // already issued one.
    [[nodiscard]] std::optional<Refusal> report_fault(std::uint64_t capture_generation, Refusal cause);
    void teardown_overdue();

    [[nodiscard]] bool restart_required() const noexcept { return restart_required_; }
    [[nodiscard]] std::uint32_t live_pools() const noexcept { return static_cast<std::uint32_t>(pools_.size()); }
    [[nodiscard]] std::uint64_t faults_issued() const noexcept { return faults_issued_; }

private:
    struct Live {
        std::uint64_t bytes{};
        bool faulted{};
    };
    Budget budget_;
    std::map<std::uint64_t, Live> pools_;
    bool restart_required_{};
    std::uint64_t faults_issued_{};
};

} // namespace aa::consumer::gpu
