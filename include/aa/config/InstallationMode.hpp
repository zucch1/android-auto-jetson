// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace aa::config {
namespace mode {
struct File {
    int fd;
    ~File() { if (fd >= 0) ::close(fd); }
    bool trusted(uid_t owner) const {
        struct stat st{};
        return fd >= 0 && ::fstat(fd, &st) == 0 && st.st_uid == owner && !(st.st_mode & 0022);
    }
};

enum class Admission { standalone, test, refuse };

// Keep a shared lease through process exit, including all supervised sessions.
// The installer provisions the directory before enabling mode changes.
inline Admission admit(int etc, uid_t owner, bool test, int& lease) {
    constexpr int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW;
    constexpr auto refused = Admission::refuse;
    const auto normal = test ? refused : Admission::standalone;
    File dir{::openat(etc, "android-auto-receiver", flags | O_DIRECTORY)};
    if (dir.fd < 0 && errno == ENOENT) return normal;
    if (!dir.trusted(owner) || ::flock(dir.fd, LOCK_SH | LOCK_NB)) return refused;
    File file{::openat(dir.fd, "mode.conf", flags | O_NONBLOCK)};
    auto result = normal;
    if (file.fd < 0) {
        struct stat provisioned{};
        if (errno != ENOENT || ::fstatat(dir.fd, "mode.py", &provisioned, AT_SYMLINK_NOFOLLOW) == 0 ||
            errno != ENOENT) return refused;
    } else {
        struct stat st{};
        std::array<char, 513> bytes{};
        if (!file.trusted(owner) || ::fstat(file.fd, &st) || !S_ISREG(st.st_mode) ||
            (st.st_mode & 07777) != 0644 || st.st_nlink != 1 || st.st_size > 512 ||
            ::read(file.fd, bytes.data(), bytes.size()) != st.st_size) return refused;
        const std::string_view value{bytes.data(), static_cast<std::size_t>(st.st_size)};
        if (value != "standalone\n") {
            // The persistent launcher validates the complete record and installed
            // set again. No managed path ever continues into standalone main.
            if (!test || !value.starts_with("managed\n")) return refused;
            result = Admission::test;
        }
    }
    lease = dir.fd;
    dir.fd = -1;
    return result;
}
} // namespace mode

inline bool standalone_start(int argc, char** argv, const char* role) {
    mode::File etc{::open("/etc", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)};
    int lease = -1;
    if (etc.trusted(0)) {
        const bool test = argc == 2 && std::string_view{argv[1]} == "--test-managed-mode";
        const auto result = mode::admit(etc.fd, 0, test, lease);
        if (result == mode::Admission::standalone) return true;
        if (result == mode::Admission::test && role) {
            // Pass the actual image, including a directly invoked or replaced
            // binary. The check ends this process before any backend is opened.
            const int image = ::open("/proc/self/exe", O_RDONLY);
            std::array<char, 32> number{};
            std::snprintf(number.data(), number.size(), "%d", image);
            if (image >= 0 && ::fcntl(lease, F_SETFD, 0) == 0)
                ::execl("/usr/bin/python3", "python3", "-I", "/etc/android-auto-receiver/mode.py",
                        "verify", role, number.data(), static_cast<char*>(nullptr));
        }
    }
    std::fputs("AA: installation mode refused\n", stderr);
    return false;
}
} // namespace aa::config
