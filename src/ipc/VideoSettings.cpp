// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/VideoSettings.hpp>
#include <aa/config/VideoProfiles.hpp>
#include <aa/ipc/LiveApply.hpp>
#include <aa/ipc/StateFile.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <ranges>

namespace aa::ipc {
namespace {

constexpr std::array kPaths{kAutomaticVideo, kZeroCopyVideo, kCopyVideo, kSoftwareVideo};

bool valid_path(std::string_view path) {
    return std::ranges::find(kPaths, path) != kPaths.end();
}

bool valid_profile_name(std::string_view profile) {
    if (profile == kAutomaticVideo) return true;
    const auto parsed = config::parse_video_profiles(profile);
    return parsed && parsed.value().size() == 1 &&
           config::video_profile_name(parsed.value().front()) == profile;
}

bool baseline_profile(const protocol::VideoProfile& profile) {
    return profile == config::kFallbackVideoProfile ||
           profile == protocol::VideoProfile{800, 480, 30};
}

bool fits(const protocol::VideoProfile& profile, std::optional<Viewport> viewport) {
    return !viewport || (profile.width <= viewport->width && profile.height <= viewport->height);
}

bool configured(const std::vector<protocol::VideoProfile>& profiles, std::string_view profile) {
    return std::ranges::any_of(profiles, [&](const auto& candidate) {
        return config::video_profile_name(candidate) == profile;
    });
}

bool refused_saved_profile(std::string_view profile) {
    const auto parsed = config::parse_video_profiles(profile);
    return parsed && parsed.value().size() == 1 && config::phone_refuses_video_profile(parsed.value().front());
}

bool valid_cause(std::string_view cause) {
    constexpr std::array<std::string_view, 11> causes{
        "", "not_built", "runtime_missing", "layout_unqualified", "codec_unsupported",
        "colour_unsupported", "crop_unsupported", "decode_failed", "restart_required",
        "import_failed", "hardware_unavailable"};
    return std::ranges::find(causes, cause) != causes.end();
}

} // namespace

VideoSettings::VideoSettings(std::filesystem::path file, std::vector<protocol::VideoProfile> profiles,
                             bool operator_profiles)
    : writer_(std::move(file)), profiles_(std::move(profiles)), operator_profiles_(operator_profiles) {}

core::Result<void> VideoSettings::load() {
    const auto read = read_state_file(writer_.file(), 128);
    if (!read) return read.error();
    if (!read.value()) return {};
    const std::string_view state{*read.value()};
    if (state.size() < 2) return Error{ErrorCode::config_invalid};
    const auto split = state.find('\n');
    if (split >= state.size() - 1 || state.back() != '\n') return Error{ErrorCode::config_invalid};
    const auto path = state.substr(0, split);
    const auto profile = state.substr(split + 1, state.size() - split - 2);
    if (!valid_path(path) || !valid_profile_name(profile)) return Error{ErrorCode::config_invalid};
    path_ = path;
    profile_ = profile;
    return {};
}

core::Result<void> VideoSettings::save(std::string_view path, std::string_view profile) {
    const auto written = writer_.save(std::string{path} + "\n" + std::string{profile} + "\n");
    if (!written && written.error().code() != ErrorCode::trust_store_not_durable) return written;
    path_ = path;
    profile_ = profile;
    return written;
}

core::Result<void> VideoSettings::set_path(std::string_view path) {
    if (!valid_path(path)) return Error{ErrorCode::invalid_argument};
    auto saved = save(path, profile_);
    // The user chose again: a path that failed may be tried once more.
    if (saved || saved.error().code() == ErrorCode::trust_store_not_durable) {
        zero_copy_.failure.clear();
        copy_.failure.clear();
    }
    return saved;
}

core::Result<void> VideoSettings::report_support(std::string_view path, std::string_view cause) {
    if ((path != kZeroCopyVideo && path != kCopyVideo) || !valid_cause(cause)) {
        return Error{ErrorCode::invalid_argument};
    }
    (path == kZeroCopyVideo ? zero_copy_ : copy_).support = cause;
    return {};
}

std::string_view VideoSettings::route(std::string_view path) const {
    if (path != kAutomaticVideo) return path;
    return zero_copy_.usable() ? kZeroCopyVideo : kSoftwareVideo;
}

void VideoSettings::plan_route() {
    projection_path_ = path_;
    route_ = route(path_);
    wide_offer_ = wide_offer(path_);
    fell_back_ = false;
}

bool VideoSettings::wide_offer(std::string_view path) const {
    // Explicit gpu_zero_copy and software keep the baseline offer.
    return path == kAutomaticVideo ? zero_copy_.usable() : path == kCopyVideo && copy_.usable();
}

bool VideoSettings::automatic_offer_stale() const {
    return phone_active() && !projection_path_.empty() && phone_profile_ == kAutomaticVideo && !operator_profiles_ &&
           offered_ != ranked_profiles(offer_viewport_, wide_offer());
}

core::Result<void> VideoSettings::set_profile(std::string_view profile) {
    if (!valid_profile_name(profile)) return Error{ErrorCode::invalid_argument};
    if (profile != kAutomaticVideo && !configured(profiles_, profile)) return Error{ErrorCode::invalid_argument};
    return save(path_, profile);
}

bool VideoSettings::profile_offerable() const {
    return profile_ == kAutomaticVideo || configured(profiles_, profile_);
}

VideoSettings::PhoneGate VideoSettings::gate_phone() {
    if (profile_offerable()) {
        if (profile_refused_) end_phone();
        return PhoneGate::open;
    }
    if (profile_refused_) return PhoneGate::refused;
    // Record the attempt as begin_phone() would with an empty offer.
    reset_phone_selection();
    offered_.clear();
    phone_started_ = true;
    phone_profile_ = profile_;
    profile_refused_ = true;
    return PhoneGate::newly_refused;
}

std::vector<protocol::VideoProfile> VideoSettings::ranked_profiles(std::optional<Viewport> viewport,
                                                                   bool wide) const {
    std::vector<protocol::VideoProfile> ranked;
    if (wide) ranked.push_back(config::kZeroCopyVideoProfile);
    for (const auto& profile : profiles_) {
        if (baseline_profile(profile)) ranked.push_back(profile);
    }
    std::ranges::sort(ranked, [&](const auto& a, const auto& b) {
        if (fits(a, viewport) != fits(b, viewport)) return fits(a, viewport);
        return fits(a, viewport) ? a.width > b.width : a.width < b.width;
    });
    if (!ranked.empty() && !fits(ranked.front(), viewport)) {
        // Keep one legible offer when even the smallest baseline exceeds the viewport.
        ranked.resize(1);
    } else {
        std::erase_if(ranked, [&](const auto& profile) { return !fits(profile, viewport); });
    }
    return ranked;
}

std::vector<config::ContentMargins::Offer> VideoSettings::margin_offers() const {
    std::vector<config::ContentMargins::Offer> offers;
    const auto add = [&](const std::vector<protocol::VideoProfile>& profiles) {
        auto offer = config::offer_extents(profiles);
        if (!offer.empty() && std::ranges::find(offers, offer) == offers.end()) offers.push_back(std::move(offer));
    };
    // The automatic profile, exactly as begin_phone() builds it.
    if (operator_profiles_) {
        add(profiles_);
    } else {
        add(ranked_profiles(std::nullopt, false));
        // A ranking depends only on which profiles fit the viewport. Each fit
        // set is reached by a viewport whose sides are profile sides or 0.
        std::vector<std::uint16_t> widths{0};
        std::vector<std::uint16_t> heights{0};
        for (const auto& profile : profiles_) {
            widths.push_back(profile.width);
            heights.push_back(profile.height);
        }
        for (const auto width : widths) {
            for (const auto height : heights) add(ranked_profiles(Viewport{width, height, 0}, false));
        }
        // With 1080p60 on top, a viewport that does not fit the larger profile gets
        // one of the baseline offers above. After them, so the reference
        // profile (the first extent) stays the baseline's. The larger profile
        // can be followed by any baseline profile that fits it.
        add(ranked_profiles(std::nullopt, true));
        add(ranked_profiles(Viewport{config::kZeroCopyVideoProfile.width, config::kZeroCopyVideoProfile.height, 0},
                            true));
    }
    // A fixed profile: set_profile() accepts any configured one.
    for (const auto& profile : profiles_) add({profile});
    return offers;
}

std::vector<VideoOption> VideoSettings::options(std::optional<Viewport> viewport) const {
    std::vector<VideoOption> result;
    const auto automatic_route = route(kAutomaticVideo);
    for (const auto path : kPaths) {
        const bool cpu = path == kSoftwareVideo;
        const auto reason = cpu ? "Baseline path for the 480p30 and 720p30 H.264 profiles."
            : path == kAutomaticVideo ? "Use the zero-copy GPU path when the display reports it usable, software otherwise."
            : path == kZeroCopyVideo ? "Requires display support. The automatic path uses it when the display reports it usable."
            : "Requires display support. This hardware path is outside the automatic baseline.";
        result.push_back({{"kind", "path"}, {"value", std::string{path}},
                          {"takes_effect", "next_session"}, {"apply_class", std::string{to_string(ApplyClass::live_gap)}},
                          {"qualified", cpu ? "true" : "false"}, {"recommended", path == automatic_route ? "true" : "false"},
                          {"reason", reason}});
    }
    const auto ranked = ranked_profiles(viewport, wide_offer());
    // A phone only proves acceptance by selecting an index. Its alternate
    // profiles are unknown, even when they have the same codec.
    const protocol::VideoProfile* recommended = ranked.empty() ? nullptr : &ranked.front();
    if (selected_ && baseline_profile(*selected_) && fits(*selected_, viewport)) {
        recommended = &*selected_;
    }
    // The larger profile is no row of its own: recommend `automatic`, which offers it.
    const bool recommend_automatic = !operator_profiles_ && recommended && *recommended == config::kZeroCopyVideoProfile;
    result.push_back({{"kind", "profile"}, {"value", std::string{kAutomaticVideo}},
                      {"takes_effect", "next_session"}, {"apply_class", std::string{to_string(ApplyClass::reconnect)}}, {"recommended", recommend_automatic ? "true" : "false"}, {"available", "true"},
                      {"reason", operator_profiles_
                           ? "Offer the receiver's --video-profiles list in the operator's order."
                           : recommend_automatic
                           ? "Offer 1080p60 first, which the display reported it can run on this path, then the baseline profiles."
                           : "Offer the baseline profiles in panel preference order."}});
    for (const auto& candidate : profiles_) {
        const bool accepted = selected_ == candidate;
        const char* reason = !baseline_profile(candidate) ? "Outside the current automatic profile baseline."
            : !fits(candidate, viewport) ? "Larger than the reported display viewport."
            : accepted ? "The current phone selected this baseline profile."
            : viewport ? "Fits the reported viewport. Phone acceptance is unknown."
                       : "Baseline profile. Viewport and phone acceptance are unknown.";
        result.push_back({{"kind", "profile"}, {"value", config::video_profile_name(candidate)},
                          {"takes_effect", "next_session"}, {"apply_class", std::string{to_string(ApplyClass::reconnect)}}, {"qualified", baseline_profile(candidate) ? "true" : "false"},
                          {"recommended", !recommend_automatic && recommended && *recommended == candidate ? "true" : "false"},
                          {"phone", accepted ? "accepted" : "unknown"}, {"available", "true"},
                          {"reason", reason}});
    }
    if (!profile_offerable()) {
        // The saved choice stays visible so a UI can show and replace it (#347).
        result.push_back({{"kind", "profile"}, {"value", profile_}, {"takes_effect", "next_session"}, {"apply_class", std::string{to_string(ApplyClass::reconnect)}},
                          {"qualified", "false"}, {"recommended", "false"}, {"phone", "unknown"},
                          {"available", "false"},
                          {"reason", refused_saved_profile(profile_)
                               ? "Saved choice, but phones refuse H.264 at 2560x1440 and above (#405). "
                                 "No phone session starts. Choose H.265 or a lower profile."
                               : "Saved choice, but the receiver's --video-profiles list no longer includes it. "
                                 "No phone session starts. Choose another profile."}});
    }
    return result;
}

VideoOption VideoSettings::status(std::optional<Viewport> viewport, bool projecting) const {
    const auto ranked = ranked_profiles(viewport, wide_offer());
    const auto preferred = ranked.empty() ? std::string{} : config::video_profile_name(ranked.front());
    const auto active_path = projecting ? projection_path_ : path_;
    // Why this projection lost, or was not given, the 1080p60 offer.
    const auto withheld = projecting && projection_path_ == kCopyVideo ? copy_.failure
        : fell_back_ ? zero_copy_.failure : std::string{};
    return {
        {"requested.path", path_}, {"requested.profile", profile_},
        {"projection.path", active_path},
        {"planned.path", projecting ? route_ : std::string{route(path_)}},
        {"effective.path", projecting ? effective_path_ : ""},
        {"effective.profile", selected_ ? config::video_profile_name(*selected_) : ""},
        {"session.profile", phone_started_ ? phone_profile_ : ""},
        {"offered.profile", offered_.empty() ? "" : config::video_profile_name(offered_.front())},
        {"recommended.path", std::string{route(kAutomaticVideo)}}, {"preferred.profile", preferred},
        {"path.cause", path_cause_.empty() ? withheld : path_cause_},
        // 1.25.0: why `automatic` does not use zero copy. Empty when it does,
        // or while the display has reported nothing.
        {"automatic.cause", !zero_copy_.failure.empty() ? zero_copy_.failure : zero_copy_.support.value_or("")},
        {"path.override", path_override_ ? "true" : "false"},
        {"profile.operator_list", operator_profiles_ ? "true" : "false"},
        {"profile.status", !phone_started_ ? "idle" : offered_.empty() ? "profile_unavailable"
            : selected_ ? "selected" : selection_timeout_ ? "selection_timeout" : "awaiting_phone"},
        {"profile.cause", selected_ && *selected_ != offered_.front() ? "phone_selected_alternate" : ""},
        {"projection", projecting ? std::to_string(projection_) : "0"},
        // 1.28.0: whether the requested values are on disk.
        {"save", std::string{to_string(writer_.state())}},
        // 1.10.0: how ApplySettingsNow applies each choice.
        {"apply_class.path", std::string{to_string(ApplyClass::live_gap)}},
        {"apply_class.profile", std::string{to_string(ApplyClass::reconnect)}},
    };
}

core::Result<void> VideoSettings::report_path(std::uint64_t projection, std::string_view effective,
                                               std::string_view cause, bool operator_override) {
    if (projection == 0 || projection != projection_ || projection_path_.empty()) {
        return Error{ErrorCode::session_illegal_transition};
    }
    if ((effective.empty() && cause.empty()) || !valid_cause(cause) ||
        (!effective.empty() && !cause.empty() && (!operator_override || cause != "hardware_unavailable")) ||
        (!effective.empty() && effective != kSoftwareVideo && effective != kCopyVideo &&
         effective != kZeroCopyVideo && !(operator_override && (effective == "gpu_upload" || effective == "gpu_blit"))) ||
        (!operator_override && !effective.empty() &&
         effective != route_)) {
        return Error{ErrorCode::invalid_argument};
    }
    if (!operator_override && effective.empty() && projection_path_ == kAutomaticVideo && route_ == kZeroCopyVideo) {
        // Only `automatic` falls back: the display reopens with software, and
        // LiveApply replaces a phone session that was offered 1080p60.
        zero_copy_.failure = cause;
        route_ = kSoftwareVideo;
        wide_offer_ = false;
        fell_back_ = true;
        effective_path_.clear();
        path_cause_.clear();
        path_override_ = false;
        return {};
    }
    if (!operator_override && effective.empty() && projection_path_ == kCopyVideo && wide_offer_) {
        // An explicit path never becomes software. It only loses 1080p60: the
        // display tries it again on the baseline session LiveApply asks for.
        copy_.failure = cause;
        wide_offer_ = false;
        fell_back_ = true;
        if (automatic_offer_stale()) {
            // The result is still open until that retry reports;
            // status() shows the cause meanwhile.
            effective_path_.clear();
            path_cause_.clear();
            path_override_ = false;
            return {};
        }
    }
    effective_path_ = effective;
    path_cause_ = cause;
    path_override_ = operator_override;
    return {};
}

void VideoSettings::switch_path_now(bool keep_effective) {
    if (projection_path_.empty()) return;
    plan_route();
    ++path_attempt_;
    if (keep_effective) return;
    effective_path_.clear();
    path_cause_.clear();
    path_override_ = false;
}

void VideoSettings::begin_projection() {
    ++projection_;
    plan_route();
    effective_path_.clear();
    path_cause_.clear();
    path_override_ = false;
}

void VideoSettings::end_projection() {
    projection_path_.clear();
    route_.clear();
    wide_offer_ = false;
    fell_back_ = false;
    end_phone();
}

std::vector<protocol::VideoProfile> VideoSettings::begin_phone(std::optional<Viewport> viewport) {
    reset_phone_selection();
    ++phone_generation_;
    phone_started_ = true;
    phone_profile_ = profile_;
    profile_refused_ = false;
    offered_.clear();
    offer_viewport_ = viewport;
    if (profile_ == kAutomaticVideo) {
        offered_ = operator_profiles_ ? profiles_ : ranked_profiles(viewport, wide_offer());
    } else {
        const auto found = std::ranges::find_if(profiles_, [&](const auto& candidate) {
            return config::video_profile_name(candidate) == profile_;
        });
        if (found != profiles_.end()) offered_.push_back(*found);
        profile_refused_ = offered_.empty();
    }
    return offered_;
}

void VideoSettings::observe_phone(protocol::VideoProfile profile) {
    if (std::ranges::find(offered_, profile) != offered_.end()) selected_ = profile;
}

void VideoSettings::reset_phone_selection() {
    selected_.reset();
    selection_timeout_ = false;
}

void VideoSettings::phone_selection_timeout() {
    if (!selected_) selection_timeout_ = true;
}

void VideoSettings::retire_phone() {
    // An empty offer from begin_phone() is an actual unavailable choice.
    // Keep that result until the next offer or the end of projection.
    if (phone_started_ && !offered_.empty()) end_phone();
}

void VideoSettings::end_phone() {
    offered_.clear();
    reset_phone_selection();
    phone_started_ = false;
    profile_refused_ = false;
}

} // namespace aa::ipc
