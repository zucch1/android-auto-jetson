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
    : file_(std::move(file)), profiles_(std::move(profiles)), operator_profiles_(operator_profiles) {}

core::Result<void> VideoSettings::load() {
    const auto read = read_state_file(file_, 128);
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
    const auto written = write_state_file(file_, std::string{path} + "\n" + std::string{profile} + "\n");
    if (!written && written.error().code() != ErrorCode::trust_store_not_durable) return written;
    path_ = path;
    profile_ = profile;
    return written;
}

core::Result<void> VideoSettings::set_path(std::string_view path) {
    if (!valid_path(path)) return Error{ErrorCode::invalid_argument};
    return save(path, profile_);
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

std::vector<protocol::VideoProfile> VideoSettings::ranked_profiles(std::optional<Viewport> viewport) const {
    std::vector<protocol::VideoProfile> ranked;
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
        add(ranked_profiles(std::nullopt));
        // A ranking depends only on which profiles fit the viewport. Each fit
        // set is reached by a viewport whose sides are profile sides or 0.
        std::vector<std::uint16_t> widths{0};
        std::vector<std::uint16_t> heights{0};
        for (const auto& profile : profiles_) {
            widths.push_back(profile.width);
            heights.push_back(profile.height);
        }
        for (const auto width : widths) {
            for (const auto height : heights) add(ranked_profiles(Viewport{width, height, 0}));
        }
    }
    // A fixed profile: set_profile() accepts any configured one.
    for (const auto& profile : profiles_) add({profile});
    return offers;
}

std::vector<VideoOption> VideoSettings::options(std::optional<Viewport> viewport) const {
    std::vector<VideoOption> result;
    for (const auto path : kPaths) {
        const bool cpu = path == kSoftwareVideo;
        const auto reason = cpu ? "Baseline path for the 480p30 and 720p30 H.264 profiles."
            : path == kAutomaticVideo ? "Use the highest qualified path available to the display."
            : "Requires display support. This hardware path is outside the automatic baseline.";
        result.push_back({{"kind", "path"}, {"value", std::string{path}},
                          {"takes_effect", "next_session"}, {"apply_class", std::string{to_string(ApplyClass::live_gap)}},
                          {"qualified", cpu ? "true" : "false"}, {"recommended", cpu ? "true" : "false"},
                          {"reason", reason}});
    }
    const auto ranked = ranked_profiles(viewport);
    // A phone only proves acceptance by selecting an index. Its alternate
    // profiles are unknown, even when they have the same codec.
    const protocol::VideoProfile* recommended = ranked.empty() ? nullptr : &ranked.front();
    if (selected_ && baseline_profile(*selected_) && fits(*selected_, viewport)) {
        recommended = &*selected_;
    }
    result.push_back({{"kind", "profile"}, {"value", std::string{kAutomaticVideo}},
                      {"takes_effect", "next_session"}, {"apply_class", std::string{to_string(ApplyClass::reconnect)}}, {"recommended", "false"}, {"available", "true"},
                      {"reason", operator_profiles_
                           ? "Offer the receiver's --video-profiles list in the operator's order."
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
                          {"recommended", recommended && *recommended == candidate ? "true" : "false"},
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
    const auto ranked = ranked_profiles(viewport);
    const auto preferred = ranked.empty() ? std::string{} : config::video_profile_name(ranked.front());
    const auto active_path = projecting ? projection_path_ : path_;
    return {
        {"requested.path", path_}, {"requested.profile", profile_},
        {"projection.path", active_path},
        {"planned.path", active_path == kAutomaticVideo ? std::string{kSoftwareVideo} : active_path},
        {"effective.path", projecting ? effective_path_ : ""},
        {"effective.profile", selected_ ? config::video_profile_name(*selected_) : ""},
        {"session.profile", phone_started_ ? phone_profile_ : ""},
        {"offered.profile", offered_.empty() ? "" : config::video_profile_name(offered_.front())},
        {"recommended.path", std::string{kSoftwareVideo}}, {"preferred.profile", preferred},
        {"path.cause", path_cause_},
        {"path.override", path_override_ ? "true" : "false"},
        {"profile.operator_list", operator_profiles_ ? "true" : "false"},
        {"profile.status", !phone_started_ ? "idle" : offered_.empty() ? "profile_unavailable"
            : selected_ ? "selected" : selection_timeout_ ? "selection_timeout" : "awaiting_phone"},
        {"profile.cause", selected_ && *selected_ != offered_.front() ? "phone_selected_alternate" : ""},
        {"projection", projecting ? std::to_string(projection_) : "0"},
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
         effective != (projection_path_ == kAutomaticVideo ? kSoftwareVideo : std::string_view{projection_path_}))) {
        return Error{ErrorCode::invalid_argument};
    }
    effective_path_ = effective;
    path_cause_ = cause;
    path_override_ = operator_override;
    return {};
}

void VideoSettings::switch_path_now(bool keep_effective) {
    if (projection_path_.empty()) return;
    projection_path_ = path_;
    ++path_attempt_;
    if (keep_effective) return;
    effective_path_.clear();
    path_cause_.clear();
    path_override_ = false;
}

void VideoSettings::begin_projection() {
    ++projection_;
    projection_path_ = path_;
    effective_path_.clear();
    path_cause_.clear();
    path_override_ = false;
}

void VideoSettings::end_projection() {
    projection_path_.clear();
    end_phone();
}

std::vector<protocol::VideoProfile> VideoSettings::begin_phone(std::optional<Viewport> viewport) {
    reset_phone_selection();
    ++phone_generation_;
    phone_started_ = true;
    phone_profile_ = profile_;
    profile_refused_ = false;
    offered_.clear();
    if (profile_ == kAutomaticVideo) {
        offered_ = operator_profiles_ ? profiles_ : ranked_profiles(viewport);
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
