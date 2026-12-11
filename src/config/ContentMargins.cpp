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

bool keeps_floor(const Screen& screen, ScreenExtent extent) {
    return invalid_screen_field(screen, extent.width, extent.height).empty() && !pane_too_small(screen, extent);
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

Screen ContentMargins::stream_margins(ScreenExtent to) const {
    Screen source;
    if (primary_) {
        source = scale_screen(advertised_, *primary_, to);
    } else if (!supported_.empty()) {
        source = scale_screen(link_baseline_.value_or(baseline_), supported_.front(), to);
    }
    Screen out;
    out.width_margin = source.width_margin;
    out.height_margin = source.height_margin;
    return out;
}

// The screen select() carries an echoed geometry to when the phone selects
// `to` on the same link without a new discovery. set() checks it for every
// stream in the active offer, so a reselection cannot shrink the pane. The
// session's stream margins stay in place, so they count against the floor.
Screen ContentMargins::carried(Geometry echoed, ScreenExtent to) const {
    return with_margins(stream_margins(to), echoed, to);
}

bool ContentMargins::startup_valid(const Screen& baseline, const std::optional<Geometry>& request) const {
    if (offers_.empty()) return false;
    for (const auto& offer : offers_) {
        const auto primary = offer.front();
        auto startup = scale_screen(baseline, supported_.front(), primary);
        if (request) startup = with_margins(std::move(startup), *request, primary);
        if (!invalid_offered_screen(startup, offer).empty()) return false;
    }
    return true;
}

core::Result<void> ContentMargins::check_baseline(const Screen& baseline) {
    const std::lock_guard lock(mutex_);
    if (!startup_valid(baseline, requested_)) return Error{ErrorCode::invalid_argument};
    return {};
}

core::Result<void> ContentMargins::set_baseline(Screen baseline) {
    const std::lock_guard lock(mutex_);
    if (!startup_valid(baseline, requested_)) return Error{ErrorCode::invalid_argument};
    baseline_ = std::move(baseline);
    refused_ = false;
    return {};
}

core::Result<void> ContentMargins::refresh_baseline(Screen baseline) {
    const std::lock_guard lock(mutex_);
    if (!startup_valid(baseline, requested_)) return Error{ErrorCode::invalid_argument};
    baseline_ = std::move(baseline);
    return {};
}

std::optional<ContentMargins::Advertised> ContentMargins::advertised() {
    const std::lock_guard lock(mutex_);
    if (!primary_) return std::nullopt;
    return Advertised{*primary_, advertised_};
}

void ContentMargins::readvertise_insets(std::optional<ScreenInsets> content, std::optional<ScreenInsets> stable) {
    const std::lock_guard lock(mutex_);
    if (!primary_) return;
    advertised_.content_insets = content;
    advertised_.stable_content_insets = stable;
}

core::Result<ContentMargins::Outcome> ContentMargins::set(Geometry value, Clock::time_point now) {
    const std::lock_guard lock(mutex_);
    expire(now);
    if (outcome_ == Outcome::pending) return Error{ErrorCode::session_illegal_transition};
    if (std::ranges::find(supported_, value.extent) == supported_.end() ||
        (effective_ && value.extent != effective_->extent)) {
        return Error{ErrorCode::invalid_argument};
    }
    // Reject oversized input in its own stream before any scaling.
    Screen edges;
    edges.margins = value.margins;
    if (!invalid_screen_field(edges, value.extent.width, value.extent.height).empty()) {
        return Error{ErrorCode::invalid_argument};
    }
    // A live update sends these exact edges for the stream in use, inside the
    // running session's stream margins: keep the floor there without
    // rounding. Once echoed, these edges stay on the link: a stop and start
    // that selects another stream of the active offer gets them carried by
    // select(). Check that carry for every stream the phone can still select
    // on this link. A request that does not go live (managed wired, no
    // selected stream, or after an unacknowledged update) only leads a later
    // session, so the running screen does not constrain it (review of #351).
    const bool goes_live = effective_ && live_ && !unacknowledged_;
    if (goes_live && (!keeps_floor(carried(value, value.extent), value.extent) ||
                      !std::ranges::all_of(active_, [&](ScreenExtent to) { return keeps_floor(carried(value, to), to); }))) {
        return Error{ErrorCode::invalid_argument};
    }
    // A request may also lead any later session: check the startup screen
    // begin() would advertise for every offer this receiver can send, scaled
    // to each stream the phone may select from it.
    if (!startup_valid(baseline_, value)) return Error{ErrorCode::invalid_argument};
    requested_ = value;
    skipped_ = false;
    refused_ = false;
    if (!effective_) {
        outcome_ = primary_ && !live_ ? Outcome::restart_required : Outcome::next_session;
    } else if (!goes_live) {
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
    Status result{outcome_, effective_, skipped_};
    result.refused = refused_;
    if (effective_ && primary_) {
        const auto stream = scale_screen(advertised_, *primary_, effective_->extent);
        result.width_margin = stream.width_margin.value_or(0);
        result.height_margin = stream.height_margin.value_or(0);
    }
    return result;
}

std::optional<Screen> ContentMargins::begin(std::span<const ScreenExtent> offer, bool live) {
    std::function<void()> observer;
    std::optional<Screen> result;
    {
        const std::lock_guard lock(mutex_);
        result = begin_locked(offer, live);
        if (!result) observer = on_refused_;
    }
    // Outside the lock: the observer may read status().
    if (observer) observer();
    return result;
}

bool ContentMargins::refused() {
    const std::lock_guard lock(mutex_);
    return refused_;
}

void ContentMargins::set_refusal_observer(std::function<void()> observer) {
    const std::lock_guard lock(mutex_);
    on_refused_ = std::move(observer);
}

std::optional<Screen> ContentMargins::begin_locked(std::span<const ScreenExtent> offer, bool live) {
    fail_pending();
    live_ = live;
    sent_ = false;
    effective_.reset();
    confirmed_.reset();
    active_.assign(offer.begin(), offer.end());
    skipped_ = false;
    // A second discovery on the same link (same offer) advertises exactly
    // what the first one did, description and margins together: neither a
    // description nor margins queued for the next session can change it, so
    // it can never be refused (review of #351). A newer margin request it
    // does not carry waits for the next link.
    if (link_ && std::ranges::equal(link_->offer, offer)) {
        primary_ = offer.front();
        advertised_ = link_->screen;
        skipped_ = link_->skipped;
        refused_ = false;
        if (requested_ && requested_ != link_->request && outcome_ != Outcome::idle) {
            outcome_ = Outcome::restart_required;
        }
        return advertised_;
    }
    // Any other discovery before end() keeps the baseline of the link's first.
    if (!link_baseline_) link_baseline_ = baseline_;
    const Screen& baseline = *link_baseline_;
    if (offer.empty() || supported_.empty()) {
        primary_.reset();
        advertised_ = baseline;
        return advertised_;
    }
    primary_ = offer.front();
    advertised_ = scale_screen(baseline, supported_.front(), offer.front());
    const bool checked = std::ranges::any_of(offers_, [&](const Offer& known) {
        return std::ranges::equal(known, offer);
    });
    if (requested_) {
        auto startup = with_margins(advertised_, *requested_, offer.front());
        if (checked && invalid_offered_screen(startup, offer).empty()) {
            advertised_ = std::move(startup);
        } else {
            // Keep projecting on the baseline, but let the consumer tell this
            // request apart from one still waiting for its session.
            skipped_ = true;
        }
    }
    // Whatever is advertised must keep the floor in this exact offer. The
    // baseline was only checked together with the stored request, and an
    // offer the receiver did not declare was never checked at all (review of
    // #351): refuse the offer rather than send a small pane.
    if (!invalid_offered_screen(advertised_, offer).empty()) {
        primary_.reset();
        active_.clear();
        skipped_ = false;
        refused_ = true;
        return std::nullopt;
    }
    refused_ = false;
    // This start advertises the stored request: a restart it was waiting for
    // has happened (review of #351). It reads as stored, with no running
    // selection to update yet, until the phone selects a stream.
    if (requested_ && !skipped_ && outcome_ == Outcome::restart_required) outcome_ = Outcome::next_session;
    link_ = Link{{offer.begin(), offer.end()}, advertised_, skipped_,
                 skipped_ ? std::nullopt : requested_};
    return advertised_;
}

void ContentMargins::select(std::optional<ScreenExtent> extent) {
    const std::lock_guard lock(mutex_);
    if (effective_ && extent == effective_->extent) return;
    fail_pending();
    effective_.reset();
    if (extent && primary_) {
        const auto screen = confirmed_ ? carried(*confirmed_, *extent)
                                       : scale_screen(advertised_, *primary_, *extent);
        effective_ = Geometry{*extent, screen.margins.value_or(ScreenInsets{})};
    }
}

std::string_view ContentMargins::live_insets_problem(ScreenExtent stream, ScreenInsets content,
                                                    ScreenInsets stable) {
    const std::lock_guard lock(mutex_);
    if (!primary_) return "screen";
    auto screen = scale_screen(advertised_, *primary_, stream);
    if (effective_ && effective_->extent == stream) screen.margins = effective_->margins;
    screen.content_insets = content;
    screen.stable_content_insets = stable;
    if (const auto field = invalid_screen_field(screen, stream.width, stream.height); !field.empty()) return field;
    if (pane_too_small(screen, stream)) return kSmallPaneField;
    return {};
}

void ContentMargins::end() {
    const std::lock_guard lock(mutex_);
    fail_pending();
    effective_.reset();
    confirmed_.reset();
    primary_.reset();
    active_.clear();
    unacknowledged_ = false;
    link_baseline_.reset();
    link_.reset();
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
