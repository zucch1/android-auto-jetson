// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Bounded blocking socket reads/writes for the D-Bus client adapter (task 21).
// Private to src/ipc/dbus_adapter - not a public header. Poll-sliced with a
// fixed timeout so a dead bus fails with a typed error instead of hanging.

#include <aa/core/Result.hpp>
#include <aa/ipc/SharedFd.hpp>

#include <array>
#include <cstddef>
#include <cstring>
#include <span>
#include <chrono>
#include <algorithm>
#include <limits>

#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>

namespace aa::ipc::dbus_adapter::bus_io {

inline constexpr int kIoTimeoutMs = 2000;
using Deadline = std::chrono::steady_clock::time_point;
inline Deadline deadline() { return std::chrono::steady_clock::now() + std::chrono::milliseconds(kIoTimeoutMs); }
inline int remaining(Deadline until) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
    return static_cast<int>(std::clamp<std::int64_t>(ms, 0, std::numeric_limits<int>::max()));
}

// One recv. With `descriptor` it also takes the descriptors that came along:
// the first is kept, any other is closed. Without it the kernel drops them.
[[nodiscard]] inline ssize_t receive(int fd, std::span<std::uint8_t> out, SharedFd* descriptor) {
    if (descriptor == nullptr) return ::recv(fd, out.data(), out.size(), MSG_DONTWAIT);
    ::iovec data{out.data(), out.size()};
    alignas(::cmsghdr) std::array<char, CMSG_SPACE(16 * sizeof(int))> control{};
    ::msghdr message{};
    message.msg_iov = &data;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    const ssize_t count = ::recvmsg(fd, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (count < 0) return count;
    for (auto* header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS) continue;
        for (std::size_t at = 0; at + sizeof(int) <= header->cmsg_len - CMSG_LEN(0); at += sizeof(int)) {
            int received{};
            std::memcpy(&received, CMSG_DATA(header) + at, sizeof received);
            SharedFd owned{received};
            if (descriptor->get() < 0) *descriptor = owned;
        }
    }
    return count;
}

// filled_out, when supplied, reports consumed bytes on both success and error;
// framing callers use it to distinguish an idle read from a partial header.
[[nodiscard]] inline core::Result<void> read_full(int fd, std::span<std::uint8_t> out,
                                                  Deadline until = deadline(),
                                                  std::size_t* filled_out = nullptr,
                                                  SharedFd* descriptor = nullptr) {
    std::size_t filled = 0;
    if (filled_out != nullptr) *filled_out = 0;
    // A closed connection (fd -1) must fail now: poll() ignores negative
    // descriptors and would sleep for the whole timeout instead.
    if (fd < 0) return Error{ErrorCode::transport_closed};
    while (filled < out.size()) {
        // Consume any bytes already buffered in the kernel socket before
        // checking the deadline: after a process pause (SIGSTOP/SIGCONT), the
        // rest of a frame may already be readable even though `until` elapsed.
        // At most one non-blocking recv runs once `until` has passed, so a
        // trickling peer with data always available still hits timeout in
        // bounded time.
        const bool expired = std::chrono::steady_clock::now() >= until;
        const ssize_t count = receive(fd, out.subspan(filled), descriptor);
        if (count > 0) {
            filled += static_cast<std::size_t>(count);
            if (filled_out != nullptr) *filled_out = filled;
            if (filled == out.size()) return {};
            if (expired) return Error{ErrorCode::timeout};
            continue;
        }
        if (count == 0) {
            return Error{ErrorCode::transport_closed};
        }
        if (errno == EINTR) {
            if (expired) return Error{ErrorCode::timeout};
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return Error{errno == ECONNRESET ? ErrorCode::transport_closed : ErrorCode::transport_io};
        }
        if (expired) return Error{ErrorCode::timeout};
        ::pollfd descriptor{fd, POLLIN, 0};
        const int ready = ::poll(&descriptor, 1, remaining(until));
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return Error{ErrorCode::transport_io};
        }
        if (ready == 0) {
            return Error{ErrorCode::transport_io};
        }
    }
    return {};
}

// Takes only the bytes the socket already holds: never polls, never waits.
// Success with filled_out < out.size() means nothing more is available now.
[[nodiscard]] inline core::Result<void> read_available(int fd, std::span<std::uint8_t> out,
                                                       std::size_t& filled_out,
                                                       SharedFd* descriptor = nullptr) {
    filled_out = 0;
    if (fd < 0) return Error{ErrorCode::transport_closed};
    while (filled_out < out.size()) {
        const ssize_t count = receive(fd, out.subspan(filled_out), descriptor);
        if (count < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return {};
            return Error{errno == ECONNRESET ? ErrorCode::transport_closed : ErrorCode::transport_io};
        }
        if (count == 0) return Error{ErrorCode::transport_closed};
        filled_out += static_cast<std::size_t>(count);
    }
    return {};
}

[[nodiscard]] inline core::Result<void> write_full(int fd, std::span<const std::uint8_t> data,
                                                   Deadline until = deadline(),
                                                   std::size_t* sent_out = nullptr,
                                                   int passed = -1) {
    std::size_t sent = 0;
    if (sent_out != nullptr) *sent_out = 0;
    if (fd < 0) return Error{ErrorCode::transport_closed};
    while (sent < data.size()) {
        if (std::chrono::steady_clock::now() >= until) return Error{ErrorCode::timeout};
        ::pollfd descriptor{fd, POLLOUT, 0};
        const int ready = ::poll(&descriptor, 1, remaining(until));
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return Error{ErrorCode::transport_io};
        }
        if (ready == 0) {
            return Error{ErrorCode::transport_io};
        }
        // The descriptor goes with the first byte.
        ::iovec rest{const_cast<std::uint8_t*>(data.data()) + sent, data.size() - sent};
        alignas(::cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
        ::msghdr message{};
        message.msg_iov = &rest;
        message.msg_iovlen = 1;
        if (sent == 0 && passed >= 0) {
            message.msg_control = control.data();
            message.msg_controllen = control.size();
            auto* header = CMSG_FIRSTHDR(&message);
            header->cmsg_level = SOL_SOCKET;
            header->cmsg_type = SCM_RIGHTS;
            header->cmsg_len = CMSG_LEN(sizeof(int));
            std::memcpy(CMSG_DATA(header), &passed, sizeof passed);
        }
        const ssize_t count = ::sendmsg(fd, &message, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (count < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return Error{errno == EPIPE || errno == ECONNRESET ? ErrorCode::transport_closed
                                                               : ErrorCode::transport_io};
        }
        sent += static_cast<std::size_t>(count);
        if (sent_out != nullptr) *sent_out = sent;
    }
    return {};
}

} // namespace aa::ipc::dbus_adapter::bus_io
