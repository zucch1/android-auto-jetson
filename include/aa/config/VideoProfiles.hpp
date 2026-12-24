// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <aa/config/Screen.hpp>
#include <aa/protocol/Messages.hpp>
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aa::config {
// The stream sizes of an offer, in offer order: the shape ContentMargins
// checks and begins sessions with.
inline std::vector<ScreenExtent> offer_extents(std::span<const protocol::VideoProfile> profiles) {
    std::vector<ScreenExtent> extents;
    for (const auto& profile : profiles) extents.push_back({profile.width, profile.height});
    return extents;
}
inline std::vector<protocol::VideoProfile> default_video_profiles() {
    return {{1280, 720, 30}, {800, 480, 30}};
}
// Atomic parse: callers retain their configuration on any failure.
inline core::Result<std::vector<protocol::VideoProfile>> parse_video_profiles(std::string_view text) {
    std::vector<protocol::VideoProfile> profiles;
    const auto number = [](std::string_view value, unsigned& out) {
        auto r = std::from_chars(value.data(), value.data() + value.size(), out);
        return !value.empty() && r.ec == std::errc{} && r.ptr == value.data() + value.size();
    };
    while (!text.empty()) {
        const auto comma = text.find(',');
        const auto item = text.substr(0, comma);
        const auto x = item.find('x'), at = item.find('@'), colon = item.find(':');
        unsigned w{}, h{}, fps{};
        if (x == item.npos || at == item.npos || colon == item.npos || !(x < at && at < colon)
            || !number(item.substr(0, x), w) || !number(item.substr(x+1, at-x-1), h)
            || !number(item.substr(at+1, colon-at-1), fps) || w > 65535 || h > 65535 || fps > 255) {
            return Error{ErrorCode::config_invalid};
        }
        const auto codec = item.substr(colon+1);
        protocol::VideoCodec selected{};
        for (const auto c : protocol::kVideoCodecs) { if (codec == protocol::codec_name(c)) { selected = c; } }
        if (static_cast<unsigned>(selected) == 0) { return Error{ErrorCode::config_invalid}; }
        protocol::VideoProfile p{static_cast<std::uint16_t>(w), static_cast<std::uint16_t>(h),
            static_cast<std::uint8_t>(fps), selected};
        if (!protocol::valid_video_profile(p) || profiles.size() >= protocol::kMaxVideoProfiles
            || std::find(profiles.begin(), profiles.end(), p) != profiles.end()) { return Error{ErrorCode::config_invalid}; }
        profiles.push_back(p);
        if (comma == text.npos) { break; }
        text.remove_prefix(comma+1);
        if (text.empty()) { return Error{ErrorCode::config_invalid}; }
    }
    if (profiles.empty()) { return Error{ErrorCode::config_invalid}; }
    return profiles;
}
inline std::string video_profile_name(const protocol::VideoProfile& profile) {
    return std::to_string(profile.width) + "x" + std::to_string(profile.height) + "@"
        + std::to_string(profile.fps) + ":" + std::string{protocol::codec_name(profile.codec)};
}

inline constexpr protocol::VideoProfile kFallbackVideoProfile{
    1280, 720, 30, protocol::VideoCodec::h264};

// What the packaged receiver's `automatic` offers first when the display has
// reported a usable zero-copy path (owner decision 2026-12-11, #186), or a
// usable nvdec_cpu path that is chosen explicitly (#483).
inline constexpr protocol::VideoProfile kZeroCopyVideoProfile{
    1920, 1080, 60, protocol::VideoCodec::h264};

// Ensures the offered list always ends with 1280x720@30:h264 so phones that
// reject all higher/custom profiles still have a universally accepted config,
// unless the caller requested exact profiles only.
inline void ensure_fallback_video_profile(std::vector<protocol::VideoProfile>& profiles,
                                          bool exact_profiles_only = false) {
    if (exact_profiles_only) {
        return;
    }
    if (std::find(profiles.begin(), profiles.end(), kFallbackVideoProfile) != profiles.end()) {
        return;
    }
    if (profiles.size() < protocol::kMaxVideoProfiles) {
        profiles.push_back(kFallbackVideoProfile);
    } else if (!profiles.empty()) {
        profiles.back() = kFallbackVideoProfile;
    } else {
        profiles.push_back(kFallbackVideoProfile);
    }
}

// Phones refuse H.264 at 2560x1440 and above (#405): the A26 logs
// "VideoCodecResolutionType 4 is not allowed for the codec type 3" and then
// either picks a lower offered profile or, with nothing else offered, ends
// the session in a reconnect loop. H.265 at the same sizes is accepted.
inline bool phone_refuses_video_profile(const protocol::VideoProfile& profile) {
    return profile.codec == protocol::VideoCodec::h264
        && std::uint32_t{profile.width} * profile.height >= std::uint32_t{2560} * 1440;
}

// Removes every profile phones refuse, keeping the order of the rest, and
// returns the removed ones in offer order. Callers log each one.
inline std::vector<protocol::VideoProfile> drop_phone_refused_video_profiles(
        std::vector<protocol::VideoProfile>& profiles) {
    std::vector<protocol::VideoProfile> dropped;
    std::copy_if(profiles.begin(), profiles.end(), std::back_inserter(dropped), phone_refuses_video_profile);
    std::erase_if(profiles, phone_refuses_video_profile);
    return dropped;
}

// --screen-* pixel values are in the first offered profile's pixels, and
// every later profile is scaled from it in one step. If phones refuse the
// first listed profile, no new basis keeps every stream's geometry exactly as
// configured, so pixel values with a refused first profile are a startup
// error (#405). A later refused entry leaves the basis unchanged.
inline bool screen_has_pixel_values(const Screen& screen) {
    return screen.width_margin || screen.height_margin || screen.margins || screen.content_insets
        || screen.stable_content_insets;
}
inline bool refused_screen_basis(const Screen& screen,
                                 std::span<const protocol::VideoProfile> listed) {
    return !listed.empty() && phone_refuses_video_profile(listed.front()) && screen_has_pixel_values(screen);
}
inline constexpr std::string_view kRefusedScreenBasis =
    "--screen-* pixel values are in the first --video-profiles entry's pixels, but phones refuse "
    "that profile (H.264 at 2560x1440 and above, #405); list the profile they describe first";

// The startup error when --exact-video-profiles leaves nothing to offer.
inline constexpr std::string_view kNoOfferableVideoProfiles =
    "--exact-video-profiles leaves no offerable profile: phones refuse H.264 at 2560x1440 "
    "and above (#405); offer h265 or a lower H.264 profile";

inline std::string video_profile_dropped_json(const protocol::VideoProfile& profile) {
    return "{\"event\":\"video_profile_dropped\",\"profile\":\"" + video_profile_name(profile)
        + "\",\"reason\":\"h264_resolution_refused\"}";
}

// The phone selected a profile other than the first (most preferred) one
// offered: a downgrade is reported, never silent (#405).
inline bool video_profile_downgraded(std::span<const protocol::VideoProfile> offered,
                                     const protocol::VideoProfile& selected) {
    return !offered.empty() && offered.front() != selected;
}

inline std::string video_profile_downgraded_json(const protocol::VideoProfile& requested,
                                                 const protocol::VideoProfile& selected) {
    return "{\"event\":\"video_profile_downgraded\",\"requested\":\"" + video_profile_name(requested)
        + "\",\"selected\":\"" + video_profile_name(selected) + "\"}";
}

// The `--video-profiles` option as both receivers accept it: atomic, so a bad
// value leaves the configured profiles untouched. Callers own the diagnostic.
inline bool parse_video_profiles_option(std::string_view text,
                                        std::vector<protocol::VideoProfile>& profiles) {
    auto parsed = parse_video_profiles(text);
    if (!parsed) { return false; }
    profiles = std::move(parsed.value());
    return true;
}
} // namespace aa::config
