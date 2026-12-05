// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace aa::consumer::gpu {

// The quiet period after which a drain without V4L2_BUF_FLAG_LAST counts as
// complete (#300), once every expected picture and every OUTPUT buffer is back.
// Measured on the Jetson (docs/gpu-video.md §8, "Drain completion").
inline constexpr std::chrono::milliseconds kDrainIdle{100};

// On what grounds a drain counts as finished. Telemetry carries the label.
enum class DrainBasis : std::uint8_t {
    none,      // not finished
    last_flag, // CAPTURE returned LAST and every OUTPUT buffer came back (preferred)
    // No LAST: every expected picture arrived exactly once (by timestamp),
    // every OUTPUT buffer came back, and nothing happened for the idle bound.
    // First measured on the L4T R39.2.2 decoder, which never sets LAST.
    all_pictures_then_idle_without_last,
};

[[nodiscard]] std::string_view drain_basis_name(DrainBasis basis) noexcept;

// §8 drain completion. Pure: the decode owner reports what it dequeued, with
// its own clock. The V4L2_EVENT_EOS event is recorded but never completes a
// drain by itself.
class DrainTracker final {
public:
    // `expected`: the timestamps of every access unit with a picture that has
    // not come out yet. `outputs_outstanding`: OUTPUT buffers queued when the
    // drain was requested, the empty flush buffer included.
    DrainTracker(std::vector<std::uint64_t> expected, std::uint32_t outputs_outstanding,
                 std::chrono::milliseconds idle, std::chrono::steady_clock::time_point issued);

    // Each returns the violation's cause, or nothing:
    // `unexpected_picture` (an unknown, unmatched or repeated timestamp) and
    // `sequence_violation` (anything on CAPTURE after LAST, or more OUTPUT
    // buffers back than were outstanding).
    std::optional<std::string> picture(std::optional<std::uint64_t> id, bool last,
                                       std::chrono::steady_clock::time_point now);
    std::optional<std::string> empty_capture(bool last, std::chrono::steady_clock::time_point now);
    std::optional<std::string> output_returned(std::chrono::steady_clock::time_point now);
    void eos_event(std::chrono::steady_clock::time_point now);

    [[nodiscard]] DrainBasis complete(std::chrono::steady_clock::time_point now) const;
    [[nodiscard]] bool all_pictures() const noexcept { return missing_.empty(); }
    [[nodiscard]] const std::set<std::uint64_t>& missing() const noexcept { return missing_; }
    [[nodiscard]] std::uint32_t outputs_outstanding() const noexcept { return outputs_; }
    [[nodiscard]] bool eos_seen() const noexcept { return eos_; }
    [[nodiscard]] bool last_seen() const noexcept { return last_; }
    // Longest silence between two drain events (or the request and the first
    // one) that was followed by another event: the evidence for the idle bound.
    [[nodiscard]] std::chrono::microseconds longest_gap() const noexcept { return longest_gap_; }

private:
    void activity(std::chrono::steady_clock::time_point now);

    std::set<std::uint64_t> missing_;
    std::uint32_t outputs_{};
    std::chrono::milliseconds idle_;
    std::chrono::steady_clock::time_point quiet_since_;
    std::chrono::microseconds longest_gap_{};
    bool last_{};
    bool eos_{};
};

} // namespace aa::consumer::gpu
