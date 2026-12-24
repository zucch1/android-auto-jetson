// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../../src/transport/socket_util.hpp"
#include <gtest/gtest.h>
#include <linux/filter.h>
#include <net/if.h>
#include <sched.h>
#include <span>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/wait.h>

namespace transport_test {
inline bool drop_all_segments(int fd) {
    sock_filter drop_all{BPF_RET | BPF_K, 0, 0, 0};
    const sock_fprog program{1, &drop_all};
    return ::setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &program, sizeof(program)) == 0;
}
inline bool can_drop_segments() {
    int probe = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const bool allowed = probe >= 0 && drop_all_segments(probe);
    aa::transport::socket_util::close_fd(probe);
    return allowed;
}
inline bool enter_private_network() {
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) return false;
    int control = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    ifreq loopback{};
    std::string_view{"lo"}.copy(loopback.ifr_name, IFNAMSIZ - 1);
    loopback.ifr_flags = IFF_UP;
    const bool up = control >= 0 && ::ioctl(control, SIOCSIFFLAGS, &loopback) == 0;
    aa::transport::socket_util::close_fd(control);
    return up && can_drop_segments();
}
// Some kernels refuse a filter on a TCP socket without CAP_NET_ADMIN. There the test process
// moves into its own user and network namespace. False when neither way is open: skip the test.
// Call it before any other socket is made. A child tries the move first, because a namespace
// that turns out to be unusable cannot be left again.
[[nodiscard]] inline bool can_vanish() {
    if (can_drop_segments()) return true;
    const pid_t child = ::fork();
    if (child == 0) ::_exit(enter_private_network() ? 0 : 1);
    int status{};
    if (child < 0 || ::waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return false;
    return enter_private_network();
}

// The phone's end of a TCP link that can go silent the way lost Wi-Fi does. A socket filter
// discards every segment before the phone's TCP sees it, so its kernel acknowledges nothing and
// answers no probe, while the other end is told nothing.
class VanishingPhone final {
public:
    explicit VanishingPhone(std::uint16_t port)
        : fd_(aa::transport::socket_util::connect_socket("127.0.0.1", port)) { EXPECT_GE(fd_, 0); }
    ~VanishingPhone() { aa::transport::socket_util::close_fd(fd_); }
    VanishingPhone(const VanishingPhone&) = delete;
    VanishingPhone& operator=(const VanishingPhone&) = delete;

    void vanish() { ASSERT_TRUE(drop_all_segments(fd_)); }
    void reappear() {
        const int unused{};
        ASSERT_EQ(::setsockopt(fd_, SOL_SOCKET, SO_DETACH_FILTER, &unused, sizeof(unused)), 0);
    }
    void send(std::span<const std::byte> bytes) {
        ASSERT_EQ(::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL), static_cast<ssize_t>(bytes.size()));
    }
    [[nodiscard]] std::size_t available() const {
        int bytes{};
        EXPECT_EQ(::ioctl(fd_, FIONREAD, &bytes), 0);
        return static_cast<std::size_t>(bytes);
    }

private:
    int fd_;
};
}
