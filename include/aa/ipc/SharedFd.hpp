// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>
#include <unistd.h>

namespace aa::ipc {

// A descriptor that closes with its last copy, so a reply or a parsed message
// that carries one stays copyable.
class SharedFd final {
public:
    SharedFd() = default;
    explicit SharedFd(int fd) : fd_(new int{fd}, [](int* value) {
        if (*value >= 0) ::close(*value);
        delete value;
    }) {}
    [[nodiscard]] int get() const noexcept { return fd_ ? *fd_ : -1; }
    [[nodiscard]] int release() noexcept {
        const int fd = get();
        if (fd_) *fd_ = -1;
        return fd;
    }

private:
    std::shared_ptr<int> fd_;
};

} // namespace aa::ipc
