// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/config/VideoProfiles.hpp>

#include <array>
#include <cstdint>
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
// service discovery with the discovery insets of request `<id>`, or the
// launch screen for 0 ("link_advertised <id>"; #361).
inline constexpr std::string_view kLiveInsetsAppliedToken = "insets_applied";
inline constexpr std::string_view kLiveInsetsFailedToken = "insets_failed";
inline constexpr std::string_view kLinkResetToken = "link_reset";
inline constexpr std::string_view kLinkAdvertisedToken = "link_advertised";

inline std::string live_insets_status(std::uint32_t id, bool applied) {
    return std::string{applied ? kLiveInsetsAppliedToken : kLiveInsetsFailedToken} + " " + std::to_string(id);
}

inline std::string link_advertised_status(std::uint32_t advertised) {
    return std::string{kLinkAdvertisedToken} + " " + std::to_string(advertised);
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

// Parses a link_advertised_status() token: the request whose discovery
// insets the new link advertised (0: the launch screen). nullopt otherwise.
inline std::optional<std::uint32_t> parse_link_advertised_status(std::string_view token) {
    return parse_status_id(token, kLinkAdvertisedToken);
}

inline bool send_video_profile_status(int fd, std::string_view status) {
    ssize_t sent;
    do {
        sent = ::send(fd, status.data(), status.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    return sent == static_cast<ssize_t>(status.size());
}

inline std::string receive_video_profile_status(int fd) {
    std::array<char, 32> buffer{};
    ssize_t received;
    do {
        received = ::recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT | MSG_TRUNC);
    } while (received < 0 && errno == EINTR);
    if (received <= 0 || received > static_cast<ssize_t>(buffer.size())) return {};
    return {buffer.data(), static_cast<std::size_t>(received)};
}

} // namespace aa::tools
