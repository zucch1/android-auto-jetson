// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/Drain.hpp>

#include <algorithm>

namespace aa::consumer::gpu {

std::string_view drain_basis_name(DrainBasis basis) noexcept {
    switch (basis) {
    case DrainBasis::last_flag: return "v4l2_buf_flag_last";
    case DrainBasis::all_pictures_then_idle_without_last: return "all_expected_pictures_then_idle_without_last";
    case DrainBasis::none: break;
    }
    return "none";
}

DrainTracker::DrainTracker(std::vector<std::uint64_t> expected, std::uint32_t outputs_outstanding,
                           std::chrono::milliseconds idle, std::chrono::steady_clock::time_point issued)
    : missing_(expected.begin(), expected.end()), outputs_(outputs_outstanding), idle_(idle), quiet_since_(issued) {}

void DrainTracker::activity(std::chrono::steady_clock::time_point now) {
    if (now > quiet_since_) {
        longest_gap_ = std::max(longest_gap_,
                                std::chrono::duration_cast<std::chrono::microseconds>(now - quiet_since_));
        quiet_since_ = now;
    }
}

std::optional<std::string> DrainTracker::picture(std::optional<std::uint64_t> id, bool last,
                                                 std::chrono::steady_clock::time_point now) {
    if (last_) {
        return "sequence_violation";
    }
    activity(now);
    if (!id || missing_.erase(*id) == 0) {
        return "unexpected_picture";
    }
    last_ = last;
    return std::nullopt;
}

std::optional<std::string> DrainTracker::empty_capture(bool last, std::chrono::steady_clock::time_point now) {
    if (last_) {
        return "sequence_violation";
    }
    activity(now);
    last_ = last;
    return std::nullopt;
}

std::optional<std::string> DrainTracker::output_returned(std::chrono::steady_clock::time_point now) {
    if (outputs_ == 0) {
        return "sequence_violation";
    }
    activity(now);
    --outputs_;
    return std::nullopt;
}

void DrainTracker::eos_event(std::chrono::steady_clock::time_point now) {
    activity(now);
    eos_ = true;
}

DrainBasis DrainTracker::complete(std::chrono::steady_clock::time_point now) const {
    if (outputs_ != 0) {
        return DrainBasis::none;
    }
    if (last_) {
        return DrainBasis::last_flag;
    }
    if (missing_.empty() && now - quiet_since_ >= idle_) {
        return DrainBasis::all_pictures_then_idle_without_last;
    }
    return DrainBasis::none;
}

} // namespace aa::consumer::gpu
