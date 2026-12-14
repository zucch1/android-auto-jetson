// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "../video_profile_status.hpp"
#include <aa/config/ContentMargins.hpp>
#include <aa/config/VideoProfiles.hpp>
#include <aa/ipc/LiveApply.hpp>
#include <aa/ipc/VideoSettings.hpp>

#include <functional>
#include <string>

namespace aa::wireless_receiver {

// The most worker statuses one supervisor turn reads.
inline constexpr unsigned kWorkerStatusLimit = 64;

struct WorkerStatusSinks final {
    ipc::LiveApply& apply;
    ipc::VideoSettings& video;
    config::ContentMargins& margins;
    std::function<void(std::optional<bool>)> navigation{};
    std::function<void(std::uint64_t)> screen_paused{};
};

// Reads what the wired worker reported (insets answers, link resets, phone
// selections) and records it, at most `limit` per turn. Nothing here settles
// an apply-now batch: that happens in LiveApply::tick. Returns true when the
// queue was read empty.
inline bool drain_worker_status(const std::function<std::string()>& receive, WorkerStatusSinks sinks,
                                ipc::LiveApply::Clock::time_point now, unsigned limit = kWorkerStatusLimit) {
    for (unsigned i = 0; i < limit; ++i) {
        const auto status = receive();
        if (status.empty()) return true;
        if (const auto insets = tools::parse_live_insets_status(status)) {
            sinks.apply.insets_result(insets->id, insets->applied, now);
        } else if (status == tools::kNavigationRequestToken || status == tools::kNavigationReleaseToken) {
            if (sinks.navigation) sinks.navigation(status == tools::kNavigationRequestToken);
        } else if (status == tools::kNavigationResetToken) {
            if (sinks.navigation) sinks.navigation(std::nullopt);
        } else if (const auto paused_gen = tools::parse_screen_paused_status(status)) {
            if (sinks.screen_paused) sinks.screen_paused(*paused_gen);
        } else if (status == tools::kLinkResetToken) {
            if (sinks.navigation) sinks.navigation(std::nullopt);
            // The old link's stream selection is gone with it (#367 round 9):
            // only a selection the worker reports after this reset counts.
            sinks.margins.select(std::nullopt);
            sinks.video.reset_phone_selection();
            sinks.apply.link_reset(now);
        } else if (const auto advertised = tools::parse_link_advertised_status(status)) {
            sinks.apply.link_advertised(advertised->content, advertised->stable, now);
        } else if (status == tools::kVideoSelectionTimeoutToken) {
            sinks.video.phone_selection_timeout();
        } else if (status == tools::kVideoSelectionResetToken) {
            sinks.margins.select(std::nullopt);
            sinks.video.reset_phone_selection();
        } else if (const auto parsed = config::parse_video_profiles(status); parsed && parsed.value().size() == 1) {
            const auto& profile = parsed.value().front();
            sinks.margins.select(config::ScreenExtent{profile.width, profile.height});
            sinks.video.observe_phone(profile);
        }
    }
    return false;
}

} // namespace aa::wireless_receiver
