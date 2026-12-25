// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

// Test-only fault injection for the trust-store replacement protocol. The
// native trust test executable links with `-Wl,--wrap=fsync -Wl,--wrap=renameat`
// so every call from the production code lands in the wrappers below; each
// wrapper falls back to the real syscall unless a fault is armed here (scoped
// activation). File and directory descriptors are told apart with fstat
// inside the wrapper, so a fault targets exactly the temp-file sync or the
// containing-directory sync.

namespace aa::trust::test::faults {

enum class Fault {
    none,
    temp_fsync,            // fail fsync() on non-directory fds (pre-rename)
    dir_fsync,             // fail fsync() on directory fds
    renameat,              // fail renameat() (pre-rename)
    temp_fsync_eintr_once, // EINTR once on the next non-directory fsync, then pass
    dir_fsync_eintr_once,  // EINTR once on the next directory fsync, then pass
    dir_fsync_eio_once,    // EIO once on the next directory fsync, then pass
};

void arm(Fault fault) noexcept;
void disarm() noexcept;
void set_observer(std::function<void()> observer);

class ScopedFault final {
public:
    explicit ScopedFault(Fault fault) noexcept { arm(fault); }
    ~ScopedFault() noexcept { disarm(); }
    ScopedFault(const ScopedFault&) = delete;
    ScopedFault& operator=(const ScopedFault&) = delete;
    ScopedFault(ScopedFault&&) = delete;
    ScopedFault& operator=(ScopedFault&&) = delete;
};

// Holds every fsync() and renameat() until released, like a stalled disk.
// Uses the observer slot. The destructor releases, and waits for the held calls
// to leave, so a failed test cannot hang.
class ScopedStall final {
public:
    ScopedStall();
    ~ScopedStall();
    ScopedStall(const ScopedStall&) = delete;
    ScopedStall& operator=(const ScopedStall&) = delete;
    void release();
    // Releases from another thread after `delay`.
    void release_after(std::chrono::milliseconds delay);

private:
    std::mutex mutex_;
    std::condition_variable released_cv_;
    bool released_{false};
    std::thread timer_;
};

} // namespace aa::trust::test::faults
