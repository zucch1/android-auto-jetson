// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <aa/core/Deadline.hpp>
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <functional>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <span>
#include <sys/socket.h>

namespace aa::transport {
// A phone that leaves Wi-Fi sends no FIN, so a wireless link ends itself when nothing at all has
// arrived for this long, not even a TCP acknowledgement (#500).
//
// Upper bound: a reconnect should finish within 15 s of the drop. The phone retries over
// Bluetooth about every 5.3 s and the new session takes about 4 s, which leaves 5.7 s.
// Lower bound: a radio stall of 3 s should survive. Idle, the next probe is at most 1 s after it.
// With up to three segments in flight, the usual case for touches and acknowledgements, the next
// retransmission is at most 4.9 s after the stall began, given linear timeouts (watch_peer).
// Known limit: with four or more in flight the kernel keeps its exponential backoff, and a stall
// of about 2 s or longer can then end a session that would have recovered.
inline constexpr std::chrono::milliseconds kPeerSilenceLimit{5000};

// Makes the peer's kernel prove it is there: with nothing in flight a keepalive probe goes out
// after 1 s of quiet and every 1 s after that, and the kernel answers even if the app is idle.
// The probe count only keeps the kernel from ending the link before kPeerSilenceLimit does.
// TCP_USER_TIMEOUT is not used: it counts from the oldest unacknowledged send instead of from
// the last sign of life, and gives up without a last retransmission.
[[nodiscard]] inline bool watch_peer(int fd) noexcept {
    const auto set = [fd](int level, int option, int value) {
        return ::setsockopt(fd, level, option, &value, sizeof(value)) == 0;
    };
    return set(SOL_SOCKET, SO_KEEPALIVE, 1) && set(IPPROTO_TCP, TCP_KEEPIDLE, 1) &&
           set(IPPROTO_TCP, TCP_KEEPINTVL, 1) && set(IPPROTO_TCP, TCP_KEEPCNT, 10) &&
           set(IPPROTO_TCP, TCP_THIN_LINEAR_TIMEOUTS, 1);
}

// Time since the peer's last segment. It is the kernel's own record, so an owner thread that
// was busy for a while does not mistake its own absence for the peer's.
[[nodiscard]] inline std::optional<std::chrono::milliseconds> peer_silence(int fd) noexcept {
    tcp_info info{};
    socklen_t size = sizeof(info);
    if (::getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &size) != 0) return std::nullopt;
    return std::chrono::milliseconds{std::min(info.tcpi_last_ack_recv, info.tcpi_last_data_recv)};
}

struct TcpIo final {
    core::Deadline::Clock::time_point until{core::Deadline::Clock::time_point::max()};
    std::function<void()> checkpoint;
    std::chrono::milliseconds checkpoint_interval{25};
    // Connected wireless links only: a listener has no peer to watch.
    bool ends_on_silent_peer{};

    core::Result<void> wait(int fd, short events, const core::CancellationToken& token) const {
        for (;;) {
            const core::Deadline deadline{until, token};
            if (auto checked = deadline.check(); !checked) return checked.error();
            if (checkpoint) checkpoint();
            if (auto checked = deadline.check(); !checked) return checked.error();
            const auto slice = std::max(std::chrono::milliseconds{1}, checkpoint_interval);
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(
                std::min(until - core::Deadline::Clock::now(),
                         std::chrono::duration_cast<core::Deadline::Clock::duration>(slice)));
            pollfd descriptor{fd, events, 0};
            const int ready = ::poll(&descriptor, 1, static_cast<int>(std::max<std::int64_t>(0, left.count())));
            if (ready < 0) {
                if (errno == EINTR) continue;
                return Error{ErrorCode::transport_io};
            }
            if (ready == 0) {
                if (ends_on_silent_peer && peer_silence(fd) >= kPeerSilenceLimit)
                    return Error{ErrorCode::transport_peer_silent};
                continue;
            }
            if (auto checked = deadline.check(); !checked) return checked.error();
            if (checkpoint) checkpoint();
            if (auto checked = deadline.check(); !checked) return checked.error();
            if ((descriptor.revents & POLLNVAL) != 0) return Error{ErrorCode::transport_closed};
            return {};
        }
    }

    core::Result<std::size_t> read(int fd, std::span<std::byte> bytes, const core::CancellationToken& token) const {
        for (;;) {
            if (auto ready = wait(fd, POLLIN, token); !ready) return ready.error();
            const auto count = ::recv(fd, bytes.data(), bytes.size(), MSG_DONTWAIT);
            if (count >= 0) return static_cast<std::size_t>(count);
            if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return Error{ErrorCode::transport_io};
        }
    }

    core::Result<std::size_t> write(int fd, std::span<const std::byte> bytes, const core::CancellationToken& token) const {
        for (;;) {
            if (auto ready = wait(fd, POLLOUT, token); !ready) return ready.error();
            const auto count = ::send(fd, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
            if (count >= 0) return static_cast<std::size_t>(count);
            if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return Error{ErrorCode::transport_io};
        }
    }
};
} // namespace aa::transport
