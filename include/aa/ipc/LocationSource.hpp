// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Location.hpp>

#include <mutex>

namespace aa::ipc {

// One slot between the control and session threads. Never queue a trail.
class LocationSource final {
public:
    // Declaration lasts through loss of GNSS lock, but never owner loss.
    void set_provider(bool enabled) {
        std::lock_guard lock{mutex_};
        provider_ = enabled;
        if (!enabled) fix_.reset();
    }
    bool declared() const {
        std::lock_guard lock{mutex_};
        return provider_;
    }
    bool update(core::Location fix, std::int64_t now = core::Location::now_ms()) {
        std::lock_guard lock{mutex_};
        if (!provider_ || !fix.valid(now) || (fix_ && fix.monotonic_ms <= fix_->monotonic_ms)) return false;
        fix_ = fix;
        return true;
    }
    void clear() {
        std::lock_guard lock{mutex_};
        fix_.reset();
    }
    // Threaded senders must finish the synchronous send before a clear can
    // return. The callback must not re-enter this source or retain the sample.
    template<class Send>
    auto with_current(Send send) {
        std::lock_guard lock{mutex_};
        return send(current_locked(core::Location::now_ms()));
    }
    std::optional<core::Location> current() {
        std::lock_guard lock{mutex_};
        // Sample after locking so the clock cannot predate a concurrent publication.
        return current_locked(core::Location::now_ms());
    }
    std::optional<core::Location> current(std::int64_t now) {
        std::lock_guard lock{mutex_};
        return current_locked(now);
    }

private:
    std::optional<core::Location> current_locked(std::int64_t now) {
        // An earlier sample (including a failed clock read) cannot prove expiry.
        if (fix_ && now < fix_->monotonic_ms) return std::nullopt;
        if (fix_ && !fix_->valid(now)) fix_.reset();
        return fix_;
    }

    mutable std::mutex mutex_;
    bool provider_{};
    std::optional<core::Location> fix_;
};

} // namespace aa::ipc
