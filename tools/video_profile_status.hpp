// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/config/Screen.hpp>
#include <aa/config/VideoProfiles.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <cerrno>
#include <sys/socket.h>

namespace aa::tools {

// The inherited supervisor/worker socket is full duplex. The worker sends
// only a bounded profile token when selection changes or times out.
inline constexpr std::string_view kVideoSelectionTimeoutToken = "selection_timeout";
inline constexpr std::string_view kVideoSelectionResetToken = "selection_reset";
// Apply now (#221): the phone echoed, or did not echo, the live insets
// request `<id>` ("insets_applied <id>"), and the worker's phone link was
// replaced inside the session ("link_reset"), and that new link sent its
// service discovery advertising these content and stable insets
// ("link_advertised <content> <stable>", each "t,b,l,r" or "-" when the
// screen carried none; #361).
inline constexpr std::string_view kLiveInsetsAppliedToken = "insets_applied";
inline constexpr std::string_view kLiveInsetsFailedToken = "insets_failed";
inline constexpr std::string_view kNavigationResetToken = "navigation_reset";
inline constexpr std::string_view kNavigationRequestToken = "navigation_request";
inline constexpr std::string_view kNavigationReleaseToken = "navigation_release";
inline constexpr std::string_view kScreenPausedToken = "screen_paused";
inline constexpr std::string_view kLinkResetToken = "link_reset";
inline constexpr std::string_view kLinkAdvertisedToken = "link_advertised";

inline std::string live_insets_status(std::uint32_t id, bool applied) {
    return std::string{applied ? kLiveInsetsAppliedToken : kLiveInsetsFailedToken} + " " + std::to_string(id);
}

// Fenced gate-close acknowledgement from the managed wired child (#269, §4.4):
// "screen_paused <odd_generation>". Bare or non-odd tokens are rejected.
inline std::string screen_paused_status(std::uint64_t generation) {
    return std::string{kScreenPausedToken} + " " + std::to_string(generation);
}

inline std::optional<std::uint64_t> parse_screen_paused_status(std::string_view token) {
    if (!token.starts_with(kScreenPausedToken)) return std::nullopt;
    token.remove_prefix(kScreenPausedToken.size());
    if (token.size() < 2 || token.front() != ' ' || token.size() > 21) return std::nullopt;
    token.remove_prefix(1);
    if (token.size() > 1 && token.front() == '0') return std::nullopt;
    std::uint64_t generation = 0;
    for (const char c : token) {
        if (c < '0' || c > '9') return std::nullopt;
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (generation > (std::numeric_limits<std::uint64_t>::max() - digit) / 10ULL) return std::nullopt;
        generation = generation * 10ULL + digit;
    }
    if (generation == 0 || (generation % 2 == 0)) return std::nullopt;
    return generation;
}

// The largest status a worker sends.
inline constexpr std::size_t kWorkerStatusMax = 128;

struct LinkAdvertised final {
    std::optional<config::ScreenInsets> content{};
    std::optional<config::ScreenInsets> stable{};
    friend bool operator==(const LinkAdvertised&, const LinkAdvertised&) = default;
};

inline std::string link_advertised_status(const LinkAdvertised& advertised) {
    const auto put = [](const std::optional<config::ScreenInsets>& insets) {
        if (!insets) return std::string{"-"};
        return std::to_string(insets->top) + "," + std::to_string(insets->bottom) + "," +
               std::to_string(insets->left) + "," + std::to_string(insets->right);
    };
    return std::string{kLinkAdvertisedToken} + " " + put(advertised.content) + " " + put(advertised.stable);
}

struct LiveInsetsStatus final {
    std::uint32_t id{};
    bool applied{};
};

// " <decimal uint32>" after a token's prefix; nullopt for anything else.
inline std::optional<std::uint32_t> parse_status_id(std::string_view token, std::string_view prefix) {
    if (!token.starts_with(prefix)) return std::nullopt;
    token.remove_prefix(prefix.size());
    if (token.size() < 2 || token.front() != ' ' || token.size() > 11) return std::nullopt;
    token.remove_prefix(1);
    std::uint64_t id = 0;
    for (const char c : token) {
        if (c < '0' || c > '9') return std::nullopt;
        id = id * 10 + static_cast<std::uint64_t>(c - '0');
    }
    if (id > 0xffffffffULL) return std::nullopt;
    return static_cast<std::uint32_t>(id);
}

// Parses a live_insets_status() token; nullopt for anything else.
inline std::optional<LiveInsetsStatus> parse_live_insets_status(std::string_view token) {
    if (const auto id = parse_status_id(token, kLiveInsetsAppliedToken)) return LiveInsetsStatus{*id, true};
    if (const auto id = parse_status_id(token, kLiveInsetsFailedToken)) return LiveInsetsStatus{*id, false};
    return std::nullopt;
}

// Parses a link_advertised_status() token; nullopt for anything else.
inline std::optional<LinkAdvertised> parse_link_advertised_status(std::string_view token) {
    if (!token.starts_with(kLinkAdvertisedToken)) return std::nullopt;
    token.remove_prefix(kLinkAdvertisedToken.size());
    // One " <group>": "-" or four decimal uint32 values separated by commas.
    const auto group = [&token]() -> std::optional<std::optional<config::ScreenInsets>> {
        if (token.empty() || token.front() != ' ') return std::nullopt;
        token.remove_prefix(1);
        const auto end = std::min(token.find(' '), token.size());
        auto text = token.substr(0, end);
        token.remove_prefix(end);
        if (text == "-") return std::optional<config::ScreenInsets>{};
        std::array<std::uint32_t, 4> values{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            const auto comma = i + 1 < values.size() ? text.find(',') : text.size();
            if (comma == std::string_view::npos) return std::nullopt;
            const auto digits = text.substr(0, comma);
            if (digits.empty() || digits.size() > 10) return std::nullopt;
            std::uint64_t value = 0;
            for (const char c : digits) {
                if (c < '0' || c > '9') return std::nullopt;
                value = value * 10 + static_cast<std::uint64_t>(c - '0');
            }
            if (value > 0xffffffffULL) return std::nullopt;
            values[i] = static_cast<std::uint32_t>(value);
            text.remove_prefix(comma == text.size() ? comma : comma + 1);
        }
        if (!text.empty()) return std::nullopt;
        return std::optional{config::ScreenInsets{values[0], values[1], values[2], values[3]}};
    };
    const auto content = group();
    if (!content) return std::nullopt;
    const auto stable = group();
    if (!stable || !token.empty()) return std::nullopt;
    return LinkAdvertised{*content, *stable};
}

inline bool send_video_profile_status(int fd, std::string_view status) {
    ssize_t sent;
    do {
        sent = ::send(fd, status.data(), status.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    return sent == static_cast<ssize_t>(status.size());
}

inline std::string receive_video_profile_status(int fd) {
    std::array<char, kWorkerStatusMax> buffer{};
    ssize_t received;
    do {
        received = ::recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT | MSG_TRUNC);
    } while (received < 0 && errno == EINTR);
    if (received <= 0 || received > static_cast<ssize_t>(buffer.size())) return {};
    return {buffer.data(), static_cast<std::size_t>(received)};
}

} // namespace aa::tools
