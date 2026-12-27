// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// TEST-ONLY managed start (#269, docs/resource-handoff.md §7). Compiled only
// into the aa-qa-* bench binaries (cmake/ManagedQA.cmake), which the Debian
// package never contains. The shipped binaries do not include this file and
// still refuse managed mode; mode.conf is only read here, never written.
//
// Managed and standalone never mix (§3.3): every Android Auto program holds a
// shared lock on /etc/android-auto-receiver while it runs. A bench binary runs
// only with that directory locked EXCLUSIVELY, on a descriptor its launcher
// passes in. So nothing installed is running, and nothing installed (or a mode
// switch) can start until the last bench process has gone.

#include <aa/config/InstallationMode.hpp>

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

namespace aa::qa {

inline constexpr char kConsumer[] = "org.custom.AndroidAutoTestGrantor";
// Kept open, and inherited by the wired worker, until exit.
inline int lease_fd = -1;
// Radio runs use the bench helper on the system bus. USB runs have no radio.
inline bool radio = false;

// True when `lease` is the exclusive lock on this installation and the
// installation is an ordinary standalone one. A machine without an
// installation has nothing to exclude.
inline bool admitted(int etc, uid_t owner, int lease) {
    constexpr int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW;
    config::mode::File dir{::openat(etc, "android-auto-receiver", flags | O_DIRECTORY)};
    if (dir.fd < 0) return errno == ENOENT;
    struct stat installed{};
    struct stat held{};
    if (!dir.trusted(owner) || ::fstat(dir.fd, &installed) || lease < 0 || ::fstat(lease, &held) ||
        installed.st_dev != held.st_dev || installed.st_ino != held.st_ino) return false;
    // Someone holds it exclusively, and that someone is our descriptor.
    if (::flock(dir.fd, LOCK_SH | LOCK_NB) == 0 || errno != EWOULDBLOCK ||
        ::flock(lease, LOCK_EX | LOCK_NB)) return false;
    config::mode::File mode{::openat(dir.fd, "mode.conf", flags | O_NONBLOCK)};
    if (mode.fd < 0) {
        struct stat provisioned{};
        return errno == ENOENT && ::fstatat(dir.fd, "mode.py", &provisioned, AT_SYMLINK_NOFOLLOW) != 0 &&
               errno == ENOENT;
    }
    std::array<char, 16> bytes{};
    const auto size = ::read(mode.fd, bytes.data(), bytes.size());
    return mode.trusted(owner) && size > 0 &&
           std::string_view{bytes.data(), static_cast<std::size_t>(size)} == "standalone\n";
}

inline constexpr std::string_view kUsb = "--test-managed-usb=";
inline constexpr std::string_view kRadio = "--test-managed-radio=";

inline std::string argument() {
    return std::string{radio ? kRadio : kUsb} + std::to_string(lease_fd);
}

// Removes "PREFIX<fd>" when it is the next argument. nullopt: absent or malformed.
inline std::optional<int> take_fd(int& argc, char** argv, std::string_view prefix) {
    if (argc < 2 || !std::string_view{argv[1]}.starts_with(prefix)) return std::nullopt;
    const std::string_view value = std::string_view{argv[1]}.substr(prefix.size());
    int fd = -1;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), fd);
    if (error != std::errc{} || end != value.data() + value.size() || fd < 0) return std::nullopt;
    for (int i = 1; i < argc; ++i) argv[i] = argv[i + 1];
    --argc;
    return fd;
}

inline bool refuse() {
    std::fputs("AA: managed test start refused\n", stderr);
    return false;
}

// Checks and removes the first argument. Call before anything else in main().
// The helper runs as root and only for radio runs; everything else never does.
inline bool start(int& argc, char** argv, bool helper = false) {
    if (::geteuid() != ::getuid() || helper != (::getuid() == 0)) return refuse();
    auto given = take_fd(argc, argv, kRadio);
    radio = given.has_value();
    if (!given && !helper) given = take_fd(argc, argv, kUsb);
    config::mode::File etc{::open("/etc", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)};
    // Kept above the descriptors the worker handoff reuses (3 and 4).
    if (!given || !etc.trusted(0) || (lease_fd = ::fcntl(*given, F_DUPFD, 10)) < 0 ||
        !admitted(etc.fd, 0, lease_fd)) return refuse();
    if (*given > 2) ::close(*given);
    return true;
}

} // namespace aa::qa
