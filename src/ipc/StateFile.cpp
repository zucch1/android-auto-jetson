// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/StateFile.hpp>

#include "../core/PosixFile.hpp"

#include <cerrno>
#include <cstdio>
#include <string>
#include <system_error>
#include <utility>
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

std::string_view to_string(SaveState state) noexcept {
    switch (state) {
    case SaveState::saved: return "saved";
    case SaveState::pending: return "pending";
    case SaveState::failed: return "failed";
    case SaveState::not_durable: return "not_durable";
    }
    return "failed";
}

StateFileWriter::StateFileWriter(std::filesystem::path file, std::chrono::milliseconds patience)
    : file_(std::move(file)), patience_(patience) {}

StateFileWriter::~StateFileWriter() {
    {
        std::lock_guard lock{mutex_};
        stop_ = true;
    }
    changed_.notify_all();
    if (thread_.joinable()) thread_.join();
}

core::Result<void> StateFileWriter::save(std::string data) {
    std::unique_lock lock{mutex_};
    if (!thread_.joinable()) {
        try {
            thread_ = std::thread{[this] { run(); }};
        } catch (const std::system_error&) {
            return Error{ErrorCode::transport_io};
        }
    }
    // The disk is already known to be slow: do not hold the caller again.
    const bool behind = writing_ || queued_;
    queued_ = std::move(data);
    if (behind) return {};
    result_.reset();
    caller_waits_ = true;
    changed_.notify_all();
    if (changed_.wait_for(lock, patience_, [this] { return result_.has_value(); })) return *result_;
    caller_waits_ = false;
    state_ = SaveState::pending;
    failure_ = false;  // this value replaces the one that failed
    return {};
}

void StateFileWriter::run() {
    std::unique_lock lock{mutex_};
    while (true) {
        changed_.wait(lock, [this] { return stop_ || queued_; });
        if (!queued_) return;
        const auto data = std::move(*queued_);
        queued_.reset();
        writing_ = true;
        lock.unlock();
        const auto written = write_state_file(file_, data);
        lock.lock();
        writing_ = false;
        const bool refused = !written && written.error().code() != ErrorCode::trust_store_not_durable;
        if (caller_waits_) {
            caller_waits_ = false;
            result_ = written;
            // Refused: the caller keeps the older value, whose state stands.
            if (!refused) {
                state_ = written ? SaveState::saved : SaveState::not_durable;
                failure_ = false;
            }
        } else if (!queued_) {  // otherwise the newer write decides
            state_ = written ? SaveState::saved : refused ? SaveState::failed : SaveState::not_durable;
            failure_ = !written;
        }
        changed_.notify_all();
    }
}

SaveState StateFileWriter::state() const {
    std::lock_guard lock{mutex_};
    return state_;
}

bool StateFileWriter::take_failure() {
    std::lock_guard lock{mutex_};
    return std::exchange(failure_, false);
}

core::Result<void> StateFileWriter::flush() {
    std::unique_lock lock{mutex_};
    changed_.wait(lock, [this] { return !writing_ && !queued_; });
    if (state_ == SaveState::failed) return Error{ErrorCode::transport_io};
    if (state_ == SaveState::not_durable) return Error{ErrorCode::trust_store_not_durable};
    return {};
}

} // namespace aa::ipc
