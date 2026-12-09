// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/config/VideoProfiles.hpp>

#include <array>
#include <cerrno>
#include <sys/socket.h>

namespace aa::tools {

// The inherited supervisor/worker socket is full duplex. The worker sends
// only a bounded profile token when selection changes or times out.
inline constexpr std::string_view kVideoSelectionTimeoutToken = "selection_timeout";
inline constexpr std::string_view kVideoSelectionResetToken = "selection_reset";
// Apply now (#221): the phone echoed, or did not echo, the live insets.
inline constexpr std::string_view kLiveInsetsAppliedToken = "insets_applied";
inline constexpr std::string_view kLiveInsetsFailedToken = "insets_not_acknowledged";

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
