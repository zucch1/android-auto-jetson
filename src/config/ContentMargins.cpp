// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/config/ContentMargins.hpp>

#include <algorithm>

namespace aa::config {
namespace {
// Callers have already checked that the margins fit inside the extent.
bool pane_too_small(const Screen& screen, ScreenExtent extent) {
    const auto m = screen.margins.value_or(ScreenInsets{});
    const std::uint64_t width = std::uint64_t{extent.width} - screen.width_margin.value_or(0) - m.left - m.right;
    const std::uint64_t height = std::uint64_t{extent.height} - screen.height_margin.value_or(0) - m.top - m.bottom;
    return width * ContentMargins::kMinPaneWidthDivisor < extent.width ||
           height * ContentMargins::kMinPaneHeightDivisor < extent.height;
}

Screen with_margins(Screen screen, ContentMargins::Geometry value, ScreenExtent to) {
    Screen geometry;
    geometry.margins = value.margins;
    screen.margins = scale_screen(geometry, value.extent, to).margins;
    return screen;
}

std::vector<ContentMargins::Offer> non_empty(std::vector<ContentMargins::Offer> offers) {
    std::erase_if(offers, [](const auto& offer) { return offer.empty(); });
    return offers;
}

std::vector<ScreenExtent> union_of(const std::vector<ContentMargins::Offer>& offers) {
    std::vector<ScreenExtent> extents;
    for (const auto& offer : offers) {
        for (const auto extent : offer) {
            if (std::ranges::find(extents, extent) == extents.end()) extents.push_back(extent);
        }
    }
    return extents;
}

} // namespace

ContentMargins::ContentMargins(Screen baseline, std::vector<Offer> offers)
    : baseline_(std::move(baseline)), offers_(non_empty(std::move(offers))), supported_(union_of(offers_)) {}

core::Result<ContentMargins::Outcome> ContentMargins::set(Geometry value, Clock::time_point now) {
    const std::lock_guard lock(mutex_);
    expire(now);
    if (outcome_ == Outcome::pending) return Error{ErrorCode::session_illegal_transition};
    if (std::ranges::find(supported_, value.extent) == supported_.end() ||
        (effective_ && value.extent != effective_->extent)) {
        return Error{ErrorCode::invalid_argument};
    }
    // A live update sends these exact edges for the stream in use: reject
    // oversized input before scaling it and keep the floor without rounding.
    const auto live = with_margins({}, value, value.extent);
    if (!invalid_screen_field(live, value.extent.width, value.extent.height).empty() ||
        pane_too_small(live, value.extent)) {
        return Error{ErrorCode::invalid_argument};
    }
    // A request may also lead any later session: check the startup screen
    // begin() would advertise for every offer this receiver can send, scaled
    // to each stream the phone may select from it.
    for (const auto& offer : offers_) {
        const auto primary = offer.front();
        const auto startup = with_margins(scale_screen(baseline_, supported_.front(), primary), value, primary);
        if (!invalid_offered_screen(startup, offer).empty()) return Error{ErrorCode::invalid_argument};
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

Screen ContentMargins::begin(std::span<const ScreenExtent> offer, bool live) {
    const std::lock_guard lock(mutex_);
    fail_pending();
    live_ = live;
    sent_ = false;
    effective_.reset();
    confirmed_.reset();
    if (offer.empty() || supported_.empty()) {
        primary_.reset();
        advertised_ = baseline_;
        return advertised_;
    }
    primary_ = offer.front();
    advertised_ = scale_screen(baseline_, supported_.front(), offer.front());
    const bool checked = std::ranges::any_of(offers_, [&](const Offer& known) {
        return std::ranges::equal(known, offer);
    });
    if (requested_ && checked) {
        auto startup = with_margins(advertised_, *requested_, offer.front());
        if (invalid_offered_screen(startup, offer).empty()) advertised_ = std::move(startup);
    }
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

std::string_view invalid_offered_screen(const Screen& screen, std::span<const ScreenExtent> profiles) {
    if (const auto field = invalid_screen_field(screen, profiles); !field.empty()) return field;
    for (const auto profile : profiles) {
        if (pane_too_small(scale_screen(screen, profiles.front(), profile), profile)) return kSmallPaneField;
    }
    return {};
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
