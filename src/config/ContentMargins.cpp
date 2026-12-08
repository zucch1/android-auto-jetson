// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/config/ContentMargins.hpp>

#include <algorithm>

namespace aa::config {
namespace {
// Callers have already checked that the margins fit inside the extent.
bool pane_too_small(const Screen& screen, ScreenExtent extent) {
    if (!screen.margins) return false;
    const auto& m = *screen.margins;
    const std::uint64_t width = extent.width - m.left - m.right;
    const std::uint64_t height = extent.height - m.top - m.bottom;
    return width * ContentMargins::kMinPaneWidthDivisor < extent.width ||
           height * ContentMargins::kMinPaneHeightDivisor < extent.height;
}

Screen with_margins(Screen screen, ContentMargins::Geometry value, ScreenExtent to) {
    Screen geometry;
    geometry.margins = value.margins;
    screen.margins = scale_screen(geometry, value.extent, to).margins;
    return screen;
}
}

core::Result<ContentMargins::Outcome> ContentMargins::set(Geometry value, Clock::time_point now) {
    const std::lock_guard lock(mutex_);
    expire(now);
    if (outcome_ == Outcome::pending) return Error{ErrorCode::session_illegal_transition};
    if (std::ranges::find(supported_, value.extent) == supported_.end() ||
        (effective_ && value.extent != effective_->extent)) {
        return Error{ErrorCode::invalid_argument};
    }
    // Reject oversized input before scaling it and check every possible
    // startup offer for rounding and for the operator's stream margins.
    if (!invalid_screen_field(with_margins({}, value, value.extent),
                              value.extent.width, value.extent.height).empty()) {
        return Error{ErrorCode::invalid_argument};
    }
    for (const auto extent : supported_) {
        const auto baseline = scale_screen(baseline_, supported_.front(), extent);
        const auto offered = with_margins(baseline, value, extent);
        for (const auto candidate : supported_) {
            const auto scaled = scale_screen(offered, extent, candidate);
            if (!invalid_screen_field(scaled, candidate.width, candidate.height).empty() ||
                pane_too_small(scaled, candidate)) {
                return Error{ErrorCode::invalid_argument};
            }
        }
    }
    requested_ = value;
    if (!effective_) {
        outcome_ = primary_ && !live_ ? Outcome::restart_required : Outcome::next_session;
    } else if (!live_ || unacknowledged_) {
        outcome_ = Outcome::restart_required;
    } else {
        outcome_ = Outcome::pending;
        deadline_ = now + kReplyTimeout;
        sent_ = false;
    }
    return outcome_;
}

ContentMargins::Status ContentMargins::status(Clock::time_point now) {
    const std::lock_guard lock(mutex_);
    expire(now);
    return {outcome_, effective_};
}

Screen ContentMargins::begin(ScreenExtent primary, bool live) {
    const std::lock_guard lock(mutex_);
    fail_pending();
    primary_ = primary;
    live_ = live;
    sent_ = false;
    effective_.reset();
    confirmed_.reset();
    advertised_ = scale_screen(baseline_, supported_.front(), primary);
    if (requested_) advertised_ = with_margins(advertised_, *requested_, primary);
    return advertised_;
}

void ContentMargins::select(std::optional<ScreenExtent> extent) {
    const std::lock_guard lock(mutex_);
    if (effective_ && extent == effective_->extent) return;
    fail_pending();
    effective_.reset();
    if (extent && primary_) {
        const auto screen = confirmed_ ? with_margins({}, *confirmed_, *extent)
                                       : scale_screen(advertised_, *primary_, *extent);
        effective_ = Geometry{*extent, screen.margins.value_or(ScreenInsets{})};
    }
}

void ContentMargins::end() {
    const std::lock_guard lock(mutex_);
    fail_pending();
    effective_.reset();
    confirmed_.reset();
    primary_.reset();
    unacknowledged_ = false;
}

std::optional<ScreenInsets> ContentMargins::take(Clock::time_point now) {
    const std::lock_guard lock(mutex_);
    expire(now);
    if (outcome_ != Outcome::pending || sent_) return std::nullopt;
    sent_ = true;
    return requested_->margins;
}

void ContentMargins::sent_failed() {
    const std::lock_guard lock(mutex_);
    fail_pending();
}

void ContentMargins::acknowledge(const ScreenInsets& reply, Clock::time_point now) {
    const std::lock_guard lock(mutex_);
    expire(now);
    if (outcome_ == Outcome::pending && sent_ && reply == requested_->margins) {
        outcome_ = Outcome::applied_live;
        effective_ = requested_;
        // Video stop deselects the stream without renegotiating the phone link.
        // Keep the echoed pixels at their original extent for the next start.
        confirmed_ = requested_;
    }
}

void ContentMargins::expire(Clock::time_point now) {
    if (outcome_ == Outcome::pending && now >= deadline_) fail_pending();
}

void ContentMargins::fail_pending() {
    if (outcome_ != Outcome::pending) return;
    outcome_ = Outcome::not_acknowledged;
    // Replies have no request ID. After a timeout on this link, a late
    // echo must never confirm a later request with the same pixel values.
    unacknowledged_ = sent_;
}

std::string_view content_margins_outcome(ContentMargins::Outcome outcome) {
    using Outcome = ContentMargins::Outcome;
    switch (outcome) {
    case Outcome::idle: return "idle";
    case Outcome::next_session: return "next_session";
    case Outcome::pending: return "pending";
    case Outcome::applied_live: return "applied_live";
    case Outcome::not_acknowledged: return "not_acknowledged";
    case Outcome::restart_required: return "restart_required";
    }
    return {};
}
} // namespace aa::config
