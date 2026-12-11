// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/StateFile.hpp>

#include "../core/PosixFile.hpp"

#include <cerrno>
#include <cstdio>
#include <string>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace aa::ipc {

core::Result<std::optional<std::string>> read_state_file(const std::filesystem::path& file,
                                                         std::size_t capacity) {
    const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return std::optional<std::string>{};
        return Error{ErrorCode::transport_io};
    }
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        ::close(fd);
        return Error{ErrorCode::transport_io};
    }
    std::string data(capacity, '\0');
    std::size_t length = 0;
    while (length < data.size()) {
        const auto count = ::read(fd, data.data() + length, data.size() - length);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            ::close(fd);
            return Error{ErrorCode::transport_io};
        }
        if (count == 0) break;
        length += static_cast<std::size_t>(count);
    }
    ::close(fd);
    if (length == data.size()) return Error{ErrorCode::config_invalid};
    data.resize(length);
    return std::optional<std::string>{std::move(data)};
}

core::Result<void> write_state_file(const std::filesystem::path& file, std::string_view data) {
    const auto filename = file.filename();
    if (filename.empty() || filename == "." || filename == "..") {
        return Error{ErrorCode::transport_io};
    }
    const auto temp = core::random_temp_name(".aa-state-");
    const int dir = ::open(file.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return Error{ErrorCode::transport_io};
    struct stat info{};
    if (::fstat(dir, &info) != 0 || !S_ISDIR(info.st_mode)) {
        ::close(dir);
        return Error{ErrorCode::transport_io};
    }
    const int fd = ::openat(dir, temp.c_str(),
                           O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        ::close(dir);
        return Error{ErrorCode::transport_io};
    }
    std::string_view pending{data};
    while (!pending.empty()) {
        const auto written = ::write(fd, pending.data(), pending.size());
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) break;
        pending.remove_prefix(static_cast<std::size_t>(written));
    }
    const bool synced = pending.empty() && core::fsync_interruptible(fd) == 0;
    const bool closed = ::close(fd) == 0;
    if (!synced || !closed || ::renameat(dir, temp.c_str(), dir, filename.c_str()) != 0) {
        ::unlinkat(dir, temp.c_str(), 0);
        ::close(dir);
        return Error{ErrorCode::transport_io};
    }
    const bool durable = core::fsync_interruptible(dir) == 0;
    ::close(dir);
    if (!durable) return Error{ErrorCode::trust_store_not_durable};
    return {};
}

} // namespace aa::ipc
