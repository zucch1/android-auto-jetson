// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Location.hpp>

#include <mutex>

namespace aa::ipc {

// One slot between the control and session threads. Never queue a trail.
class LocationSource final {
public:
    bool update(core::Location fix, std::int64_t now = core::Location::now_ms()) {
        std::lock_guard lock{mutex_};
        if (!fix.valid(now) || (fix_ && fix.monotonic_ms <= fix_->monotonic_ms)) return false;
        fix_ = fix;
        return true;
    }
    void clear() {
        std::lock_guard lock{mutex_};
        fix_.reset();
    }
    std::optional<core::Location> current(std::int64_t now = core::Location::now_ms()) {
        std::lock_guard lock{mutex_};
        if (fix_ && !fix_->valid(now)) fix_.reset();
        return fix_;
    }

private:
    std::mutex mutex_;
    std::optional<core::Location> fix_;
};

} // namespace aa::ipc
