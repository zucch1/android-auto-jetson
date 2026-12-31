// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ManagedVideo.hpp"
#include <aa/ipc/ResourceGrants.hpp>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace aa::wireless_receiver {

// One abstract Unix address per session UID, independent of replaceable
// filesystem entries and the lifetime of the session bus. Never listen on it.
// Every managed media owner holds the same socket until it drops its last
// reference, including a wired child that outlives the supervisor.
class ScreenBaseline final {
public:
    ScreenBaseline() = default;
    ScreenBaseline(const ScreenBaseline&) = delete;
    ScreenBaseline& operator=(const ScreenBaseline&) = delete;
    ~ScreenBaseline() { if (fd_ >= 0) ::close(fd_); }

    [[nodiscard]] int descriptor() const { return fd_; }
    // The errno that keeps the screen unproven, EADDRINUSE while an earlier
    // media owner lives. 0 once proven.
    [[nodiscard]] int error() const { return error_; }

    // Called before the first supervisor step. Never supplies retirement
    // proof for a grant or for decoder work in another process.
    [[nodiscard]] bool poll(ipc::ResourceGrantCore& grants, const ManagedVideoBroker& video,
                            bool listeners_open) {
        if (fd_ >= 0) return true;
        const auto fence = grants.pending_retire_fence(ipc::ResourceKind::screen);
        if (!fence || fence->grant.grant || listeners_open || video.has_connection() ||
            video.has_waiting_connection() || video.retiring_attachment() ||
            grants.screen_gate_open() || grants.screen_attached() ||
            grants.screen_active_attachment() || grants.screen_retiring_attachment()) return false;

        const int socket = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (socket < 0) {
            error_ = errno;
            return false;
        }
        // Stay clear of the worker's handoff and input descriptors (3, 4).
        const int fd = ::fcntl(socket, F_DUPFD_CLOEXEC, 5);
        if (fd < 0) error_ = errno;
        ::close(socket);
        if (fd < 0) return false;
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const auto name = "aa-managed-screen-" + std::to_string(::getuid());
        std::memcpy(address.sun_path + 1, name.data(), name.size());
        const auto size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&address), size) != 0) {
            error_ = errno;
            ::close(fd);
            return false;
        }
        if (!grants.report_baseline_clean(*fence)) {
            ::close(fd);
            return false;
        }
        error_ = 0;
        fd_ = fd;
        return true;
    }

private:
    int fd_{-1};
    int error_{};
};

} // namespace aa::wireless_receiver
