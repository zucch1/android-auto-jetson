// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Supervisor -> managed wired worker video-endpoint handoff over an inherited
// AF_UNIX SOCK_SEQPACKET socketpair (fd 3 in the managed child). The supervisor
// remains the sole owner of the consumer connection; each install message passes
// duplicated (client_fd, state_fd) descriptors via SCM_RIGHTS along with the
// negotiated limits so the child borrows the socket without SHUT_WR ownership
// and preserves monotonic frame/sequence counters across worker restarts.

#include <aa/config/ContentMargins.hpp>
#include <aa/core/Result.hpp>
#include <aa/ipc/LocationSource.hpp>
#include <aa/core/Time.hpp>
#include <aa/ipc/IdrRecovery.hpp>
#include <aa/ipc/VideoChannel.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace aa::tools {

enum class VideoHandoffKind : std::uint32_t {
    install = 1,
    clear = 2,
    // The consumer's day/night choice for the running session (#221): the
    // worker sends it to the phone through the night-mode sensor. Carried in
    // the packet's first value field (0 day, 1 night), no descriptors.
    night_mode = 3,
    // Apply now (#221): live insets for the running session, and a forced
    // focus-transition keyframe for a live video path switch.
    insets = 4,
    keyframe = 5,
    // Runtime settings (#221, 1.11.0): the IDR recovery strategy for the
    // running session, in the first value field (0 auto, 1 nudge,
    // 2 transition), no descriptors.
    idr_recovery = 6,
    screen = 7,
    location = 8,
    location_clear = 9,
    navigation_focus = 10,
};

// kind = insets: the request id, the stream width and height it was checked
// for, content and stable content insets (top, bottom, left, right), the
// link it was planned for (link resets the supervisor saw in this session),
// then the same content and stable insets in the advertised primary's pixels
// for the worker's next link (#361), then 1 for a discovery-only request.
using VideoHandoffInsets = std::array<std::uint32_t, 21>;

[[nodiscard]] inline VideoHandoffInsets to_video_handoff_insets(const config::LiveInsetsRequest& r) noexcept {
    return {r.id, r.stream.width, r.stream.height,
            r.content.top, r.content.bottom, r.content.left, r.content.right,
            r.stable.top, r.stable.bottom, r.stable.left, r.stable.right, r.link,
            r.discovery_content.top, r.discovery_content.bottom, r.discovery_content.left, r.discovery_content.right,
            r.discovery_stable.top, r.discovery_stable.bottom, r.discovery_stable.left, r.discovery_stable.right,
            r.discovery_only ? 1U : 0U};
}

[[nodiscard]] inline config::LiveInsetsRequest from_video_handoff_insets(const VideoHandoffInsets& v) noexcept {
    return {v[0], {v[1], v[2]}, {v[3], v[4], v[5], v[6]}, {v[7], v[8], v[9], v[10]}, v[11],
            {v[12], v[13], v[14], v[15]}, {v[16], v[17], v[18], v[19]}, v[20] != 0};
}

// The wired worker sends a request only on the link it was planned for:
// `link_resets` counts the link_reset tokens the worker has sent in this
// session, the same count the supervisor stamped on the request. A request
// that crossed a reset is answered as failed without reaching the phone.
[[nodiscard]] inline bool live_insets_for_link(const config::LiveInsetsRequest& request,
                                               std::uint32_t link_resets) noexcept {
    return request.link == link_resets;
}
struct VideoHandoffInsetsPacket final {
    std::uint32_t kind{};
    VideoHandoffInsets values{};
};

struct VideoHandoffPacket final {
    std::uint32_t kind{};
    std::uint32_t max_datagram_payload{};
    std::uint32_t max_access_unit_bytes{};
    std::uint32_t socket_budget_bytes{};
};

// Private same-host screen-gate handoff packet carrying the screen gate
// generation (odd=closed, even=open), the active screen attachment generation,
// and the per-attachment open generation (0 when standalone or closed; >=1 when
// open in managed mode).
struct ScreenHandoffPacket final {
    std::uint32_t kind{static_cast<std::uint32_t>(VideoHandoffKind::screen)};
    std::uint32_t open_generation{};
    std::uint64_t generation{};
    std::uint64_t attachment{};
};
static_assert(sizeof(ScreenHandoffPacket) == 24);

// Private same-host packet. No pointers, optional object representations
// or padding. A zero timestamp withdraws the previous sample.
struct LocationPacket final {
    static constexpr std::uint32_t kProvider = 8U;
    std::uint32_t kind{static_cast<std::uint32_t>(VideoHandoffKind::location)};
    std::uint32_t mask{};
    std::int64_t time{};
    std::int32_t latitude{}, longitude{};
    std::uint32_t accuracy{};
    std::int32_t speed{}, bearing{}, altitude{};
};
static_assert(sizeof(LocationPacket) == 40);

struct VideoHandoffEvent final {
    VideoHandoffKind kind{VideoHandoffKind::clear};
    std::optional<ipc::VideoProducer> producer{};
    VideoHandoffInsets insets{};
    bool night{};  // night_mode only
    ipc::IdrRecoveryStrategy idr_recovery{ipc::IdrRecoveryStrategy::auto_escalate};  // idr_recovery only
    std::uint64_t screen_generation{};
    std::uint64_t screen_attachment{};
    std::uint32_t screen_open_generation{};
    std::optional<core::Location> location{};
    bool phone_navigation_focus{true};
    bool location_provider{};
};

[[nodiscard]] inline bool send_video_handoff_bytes(int channel_fd, const void* data, std::size_t size,
                                                   int reply_fd = -1) noexcept {
    if (channel_fd < 0) return false;
    iovec iov{const_cast<void*>(data), size};
    msghdr msg{};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
    if (reply_fd >= 0) {
        msg.msg_control = control.data();
        msg.msg_controllen = control.size();
        auto* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), &reply_fd, sizeof(reply_fd));
    }
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    ssize_t sent;
    do {
        sent = ::sendmsg(channel_fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (sent < 0 && errno == EINTR);
    return sent == static_cast<ssize_t>(size);
}

[[nodiscard]] inline bool send_video_handoff_insets(int channel_fd, const VideoHandoffInsets& values) noexcept {
    const VideoHandoffInsetsPacket packet{static_cast<std::uint32_t>(VideoHandoffKind::insets), values};
    return send_video_handoff_bytes(channel_fd, &packet, sizeof(packet));
}

[[nodiscard]] inline bool send_video_handoff_idr_recovery(int channel_fd, ipc::IdrRecoveryStrategy strategy) noexcept {
    const VideoHandoffPacket packet{static_cast<std::uint32_t>(VideoHandoffKind::idr_recovery),
                                    static_cast<std::uint32_t>(strategy), 0, 0};
    return send_video_handoff_bytes(channel_fd, &packet, sizeof(packet));
}

[[nodiscard]] inline bool send_navigation_focus(int fd, bool phone) noexcept {
    const VideoHandoffPacket packet{static_cast<std::uint32_t>(VideoHandoffKind::navigation_focus),
                                    phone ? 1U : 0U, 0, 0};
    return send_video_handoff_bytes(fd, &packet, sizeof(packet));
}

[[nodiscard]] inline bool send_video_handoff_screen(int channel_fd, std::uint64_t generation,
                                                    std::uint64_t attachment = 0,
                                                    std::uint32_t open_generation = 0) noexcept {
    const ScreenHandoffPacket packet{static_cast<std::uint32_t>(VideoHandoffKind::screen),
                                     open_generation, generation, attachment};
    return send_video_handoff_bytes(channel_fd, &packet, sizeof(packet));
}

// Deliver the initial choice before a descriptor can admit a new worker.
// A full handoff socket leaves the generation pending for the next turn.
[[nodiscard]] inline bool sync_wired_screen(int fd, std::uint64_t generation,
                                            std::uint64_t attachment,
                                            std::uint32_t open_generation,
                                            std::uint64_t& sent_generation,
                                            std::uint64_t& sent_attachment,
                                            std::uint32_t& sent_open_generation) noexcept {
    if (generation == sent_generation && attachment == sent_attachment &&
        open_generation == sent_open_generation) {
        return true;
    }
    if (!send_video_handoff_screen(fd, generation, attachment, open_generation)) return false;
    sent_generation = generation;
    sent_attachment = attachment;
    sent_open_generation = open_generation;
    return true;
}

[[nodiscard]] inline bool sync_wired_screen(int fd, std::uint64_t generation,
                                            std::uint64_t& sent) noexcept {
    std::uint64_t unused_attachment = 0;
    std::uint32_t unused_open = 0;
    return sync_wired_screen(fd, generation, 0, 0, sent, unused_attachment, unused_open);
}

[[nodiscard]] inline bool send_video_handoff_keyframe(int channel_fd) noexcept {
    const VideoHandoffPacket packet{static_cast<std::uint32_t>(VideoHandoffKind::keyframe), 0, 0, 0};
    return send_video_handoff_bytes(channel_fd, &packet, sizeof(packet));
}

[[nodiscard]] inline bool validate_video_handoff_fd(int fd) noexcept {
    int accepting{}, type{};
    sockaddr_un address{};
    socklen_t address_size = sizeof(address);
    socklen_t size = sizeof(type);
    return fd >= 0 &&
           ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &address_size) == 0 &&
           address.sun_family == AF_UNIX &&
           ::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) == 0 &&
           type == SOCK_SEQPACKET &&
           ::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &size) == 0 && !accepting &&
           ::fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

[[nodiscard]] inline bool send_video_handoff_install(int channel_fd, int client_fd, int state_fd,
                                                     const ipc::NegotiatedLimits& limits) noexcept {
    if (channel_fd < 0 || client_fd < 0 || state_fd < 0 ||
        !ipc::valid_negotiated_limits(limits)) {
        return false;
    }
    VideoHandoffPacket packet{
        .kind = static_cast<std::uint32_t>(VideoHandoffKind::install),
        .max_datagram_payload = limits.max_datagram_payload,
        .max_access_unit_bytes = limits.max_access_unit_bytes,
        .socket_budget_bytes = limits.socket_budget_bytes,
    };
    iovec iov{&packet, sizeof(packet)};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * 2)> control{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
    auto* cmsg = CMSG_FIRSTHDR(&msg);
    if (cmsg == nullptr) {
        return false;
    }
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * 2);
    const std::array<int, 2> fds{client_fd, state_fd};
    std::memcpy(CMSG_DATA(cmsg), fds.data(), sizeof(fds));
    ssize_t sent;
    do {
        sent = ::sendmsg(channel_fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (sent < 0 && errno == EINTR);
    return sent == static_cast<ssize_t>(sizeof(packet));
}

[[nodiscard]] inline bool send_video_handoff_clear(int channel_fd) noexcept {
    if (channel_fd < 0) {
        return false;
    }
    VideoHandoffPacket packet{static_cast<std::uint32_t>(VideoHandoffKind::clear), 0, 0, 0};
    iovec iov{&packet, sizeof(packet)};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    ssize_t sent;
    do {
        sent = ::sendmsg(channel_fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (sent < 0 && errno == EINTR);
    return sent == static_cast<ssize_t>(sizeof(packet));
}

[[nodiscard]] inline bool send_location(int fd, bool provider, const std::optional<core::Location>& fix) noexcept {
    LocationPacket packet;
    if (provider) packet.mask = LocationPacket::kProvider;
    if (provider && fix) {
        packet.time = fix->monotonic_ms;
        packet.latitude = fix->latitude_e7;
        packet.longitude = fix->longitude_e7;
        packet.accuracy = fix->accuracy_mm;
        packet.mask |= (fix->speed_mm_s ? 1U : 0U) | (fix->bearing_e6 ? 2U : 0U) | (fix->altitude_cm ? 4U : 0U);
        packet.speed = fix->speed_mm_s.value_or(0);
        packet.bearing = fix->bearing_e6.value_or(0);
        packet.altitude = fix->altitude_cm.value_or(0);
    }
    return send_video_handoff_bytes(fd, &packet, sizeof(packet));
}

// Ordered after all prior location packets. A one-shot reply socket keeps
// acknowledgements separate from worker video status and from later clears.
[[nodiscard]] inline bool clear_worker_location(int fd, bool withdraw) noexcept {
    int reply[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, reply) != 0) return false;
    const VideoHandoffPacket packet{static_cast<std::uint32_t>(VideoHandoffKind::location_clear),
                                    withdraw ? 1U : 0U, 0, 0};
    const bool queued = send_video_handoff_bytes(fd, &packet, sizeof(packet), reply[1]);
    ::close(reply[1]);
    pollfd ready{reply[0], POLLIN, 0};
    char ack{};
    const bool confirmed = queued && ::poll(&ready, 1, 1000) > 0 &&
        ::recv(reply[0], &ack, sizeof(ack), MSG_TRUNC) == 1 && ack == 1;
    ::close(reply[0]);
    return confirmed;
}

[[nodiscard]] inline bool send_video_handoff_night_mode(int channel_fd, bool night) noexcept {
    if (channel_fd < 0) {
        return false;
    }
    VideoHandoffPacket packet{static_cast<std::uint32_t>(VideoHandoffKind::night_mode), night ? 1U : 0U, 0, 0};
    iovec iov{&packet, sizeof(packet)};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    ssize_t sent;
    do {
        sent = ::sendmsg(channel_fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (sent < 0 && errno == EINTR);
    return sent == static_cast<ssize_t>(sizeof(packet));
}

[[nodiscard]] inline core::Result<VideoHandoffEvent> receive_video_handoff(
    int channel_fd, core::Milliseconds timeout, ipc::LocationSource* location = nullptr) {
    if (channel_fd < 0) {
        return Error{ErrorCode::transport_closed};
    }
    pollfd ready{channel_fd, static_cast<short>(POLLIN | POLLRDHUP), 0};
    if (timeout.count < 0) {
        for (;;) {
            const int status = ::poll(&ready, 1, -1);
            if (status < 0 && errno == EINTR) continue;
            if (status < 0) return Error{ErrorCode::transport_io};
            break;
        }
    } else {
        const auto bounded = timeout.count > 60000 ? 60000 : timeout.count;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds{bounded};
        for (bool initial = true;; initial = false) {
            if (!initial && std::chrono::steady_clock::now() >= deadline) {
                return Error{ErrorCode::timeout};
            }
            int wait = 0;
            if (bounded > 0) {
                const auto remaining = deadline - std::chrono::steady_clock::now();
                const auto nanos =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count();
                wait = static_cast<int>(std::clamp<std::int64_t>((nanos + 999'999) / 1'000'000, 1, 60'000));
            }
            const int status = ::poll(&ready, 1, wait);
            if (status < 0 && errno == EINTR) continue;
            if (status < 0) return Error{ErrorCode::transport_io};
            if (status == 0) return Error{ErrorCode::timeout};
            break;
        }
    }

    static_assert(sizeof(VideoHandoffInsetsPacket) > sizeof(VideoHandoffPacket));
    union {
        VideoHandoffPacket packet;
        ScreenHandoffPacket screen;
        VideoHandoffInsetsPacket insets;
        LocationPacket location;
    } buffer{};
    auto& packet = buffer.packet;
    iovec iov{&buffer, sizeof(buffer)};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * 4)> control{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
    ssize_t received;
    do {
        received = ::recvmsg(channel_fd, &msg, MSG_CMSG_CLOEXEC);
    } while (received < 0 && errno == EINTR);

    std::array<int, 4> received_fds{-1, -1, -1, -1};
    std::size_t fd_count = 0;
    for (auto* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            const std::size_t bytes =
                cmsg->cmsg_len >= CMSG_LEN(0) ? (cmsg->cmsg_len - CMSG_LEN(0)) : 0;
            const std::size_t count = bytes / sizeof(int);
            const auto* src = reinterpret_cast<const int*>(CMSG_DATA(cmsg));
            for (std::size_t i = 0; i < count; ++i) {
                if (fd_count < received_fds.size()) {
                    received_fds[fd_count++] = src[i];
                } else {
                    ::close(src[i]);
                }
            }
        }
    }
    const auto close_all = [&] {
        for (std::size_t i = 0; i < fd_count; ++i) {
            if (received_fds[i] >= 0) {
                ::close(received_fds[i]);
                received_fds[i] = -1;
            }
        }
    };

    if (received < 0) {
        // The supervisor can close while worker status datagrams are still
        // queued on its side of the duplex socket.
        const auto code = errno == ECONNRESET ? ErrorCode::transport_closed
                                              : ErrorCode::transport_io;
        close_all();
        return Error{code};
    }
    if (received == 0) {
        close_all();
        return Error{ErrorCode::transport_closed};
    }
    if ((msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0) {
        close_all();
        return Error{ErrorCode::transport_io};
    }
    if (received == static_cast<ssize_t>(sizeof(ScreenHandoffPacket)) &&
        buffer.screen.kind == static_cast<std::uint32_t>(VideoHandoffKind::screen)) {
        close_all();
        if (fd_count != 0) return Error{ErrorCode::transport_io};
        VideoHandoffEvent event{VideoHandoffKind::screen};
        event.screen_generation = buffer.screen.generation;
        event.screen_attachment = buffer.screen.attachment;
        event.screen_open_generation = buffer.screen.open_generation;
        return event;
    }
    if (received == static_cast<ssize_t>(sizeof(VideoHandoffInsetsPacket)) &&
        buffer.insets.kind == static_cast<std::uint32_t>(VideoHandoffKind::insets) && fd_count == 0) {
        return VideoHandoffEvent{VideoHandoffKind::insets, std::nullopt, buffer.insets.values};
    }
    if (received == static_cast<ssize_t>(sizeof(LocationPacket)) && fd_count == 0 &&
        buffer.location.kind == static_cast<std::uint32_t>(VideoHandoffKind::location)) {
        const auto& value = buffer.location;
        if (value.mask > 15) return Error{ErrorCode::transport_io};
        VideoHandoffEvent event{VideoHandoffKind::location};
        event.location_provider = (value.mask & LocationPacket::kProvider) != 0;
        if (!event.location_provider && (value.time || value.mask)) return Error{ErrorCode::transport_io};
        if (value.time) {
            core::Location fix{value.time, value.latitude, value.longitude, value.accuracy};
            if (value.mask & 1U) fix.speed_mm_s = value.speed;
            if (value.mask & 2U) fix.bearing_e6 = value.bearing;
            if (value.mask & 4U) fix.altitude_cm = value.altitude;
            if (fix.valid(core::Location::now_ms())) event.location = fix;
        }
        return event;
    }
    if (received != static_cast<ssize_t>(sizeof(packet))) {
        close_all();
        return Error{ErrorCode::transport_io};
    }
    if (packet.kind == static_cast<std::uint32_t>(VideoHandoffKind::location_clear)) {
        if (!location || fd_count != 1 || packet.max_datagram_payload > 1 ||
            packet.max_access_unit_bytes || packet.socket_budget_bytes) {
            close_all();
            return Error{ErrorCode::transport_io};
        }
        // Synchronizes with with_current() on the session thread. Do not
        // acknowledge until even a batch already being written has finished.
        if (packet.max_datagram_payload) location->set_provider(false);
        else location->clear();
        constexpr char ack = 1;
        const auto sent = ::send(received_fds[0], &ack, sizeof(ack), MSG_NOSIGNAL | MSG_DONTWAIT);
        close_all();
        if (sent != 1) return Error{ErrorCode::transport_io};
        return VideoHandoffEvent{VideoHandoffKind::location_clear};
    }
    if (packet.kind == static_cast<std::uint32_t>(VideoHandoffKind::keyframe) && fd_count == 0) {
        return VideoHandoffEvent{VideoHandoffKind::keyframe, std::nullopt, {}};
    }
    if (packet.kind == static_cast<std::uint32_t>(VideoHandoffKind::clear)) {
        close_all();
        return VideoHandoffEvent{VideoHandoffKind::clear, std::nullopt};
    }
    if (packet.kind == static_cast<std::uint32_t>(VideoHandoffKind::screen)) {
        close_all();
        if (fd_count || packet.socket_budget_bytes) return Error{ErrorCode::transport_io};
        VideoHandoffEvent event{VideoHandoffKind::screen};
        event.screen_generation = packet.max_datagram_payload |
                                  (std::uint64_t{packet.max_access_unit_bytes} << 32);
        return event;
    }
    if (packet.kind == static_cast<std::uint32_t>(VideoHandoffKind::navigation_focus)) {
        close_all();
        if (fd_count || packet.max_datagram_payload > 1 || packet.max_access_unit_bytes ||
            packet.socket_budget_bytes) return Error{ErrorCode::transport_io};
        VideoHandoffEvent event{VideoHandoffKind::navigation_focus};
        event.phone_navigation_focus = packet.max_datagram_payload == 1;
        return event;
    }
    if (packet.kind == static_cast<std::uint32_t>(VideoHandoffKind::night_mode)) {
        const bool valid = fd_count == 0 && packet.max_datagram_payload <= 1 &&
                           packet.max_access_unit_bytes == 0 && packet.socket_budget_bytes == 0;
        close_all();
        if (!valid) return Error{ErrorCode::transport_io};
        return VideoHandoffEvent{VideoHandoffKind::night_mode, std::nullopt, {}, packet.max_datagram_payload == 1};
    }
    if (packet.kind == static_cast<std::uint32_t>(VideoHandoffKind::idr_recovery)) {
        const bool valid = fd_count == 0 &&
                           packet.max_datagram_payload <=
                               static_cast<std::uint32_t>(ipc::IdrRecoveryStrategy::transition) &&
                           packet.max_access_unit_bytes == 0 && packet.socket_budget_bytes == 0;
        close_all();
        if (!valid) return Error{ErrorCode::transport_io};
        VideoHandoffEvent event{VideoHandoffKind::idr_recovery, std::nullopt, {}};
        event.idr_recovery = static_cast<ipc::IdrRecoveryStrategy>(packet.max_datagram_payload);
        return event;
    }
    if (packet.kind != static_cast<std::uint32_t>(VideoHandoffKind::install) || fd_count != 2) {
        close_all();
        return Error{ErrorCode::transport_io};
    }
    const ipc::NegotiatedLimits limits{
        .max_datagram_payload = packet.max_datagram_payload,
        .max_access_unit_bytes = packet.max_access_unit_bytes,
        .socket_budget_bytes = packet.socket_budget_bytes,
    };
    if (!ipc::valid_negotiated_limits(limits)) {
        close_all();
        return Error{ErrorCode::protocol_negotiation_failed};
    }
    auto adopted = ipc::VideoProducer::adopt_accepted(received_fds[0], limits, received_fds[1]);
    if (!adopted) {
        close_all();
        return adopted.error();
    }
    return VideoHandoffEvent{VideoHandoffKind::install, std::move(adopted.value())};
}

} // namespace aa::tools
