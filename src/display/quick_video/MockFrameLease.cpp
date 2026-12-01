// SPDX-License-Identifier: GPL-3.0-or-later

#include "MockFrameLease.hpp"

#include <cassert>
#include <utility>

namespace aa::display::quick_video {
namespace {

bool fits(Plane plane, std::size_t rows, std::size_t width, std::size_t bytes) {
    if (plane.offset > bytes || plane.pitch < width || bytes - plane.offset < width) {
        return false;
    }
    return rows - 1 <= (bytes - plane.offset - width) / plane.pitch;
}

bool valid_layout(const MockFrame& frame) {
    if (frame.width <= 0 || frame.height <= 0 || frame.width % 2 != 0 || frame.height % 2 != 0 ||
        frame.visible_width <= 0 || frame.visible_width > frame.width ||
        frame.visible_height <= 0 || frame.visible_height > frame.height) {
        return false;
    }
    const auto width = static_cast<std::size_t>(frame.width);
    const auto height = static_cast<std::size_t>(frame.height);
    const auto size = frame.bytes.size();
    return fits(frame.y, height, width, size) && fits(frame.uv, height / 2, width, size) &&
        frame.y.offset + (height - 1) * frame.y.pitch + width <= frame.uv.offset;
}

} // namespace

MockFrameLease::MockFrameLease(std::shared_ptr<MockPool> pool, std::size_t index)
    : pool_(std::move(pool)), index_(index) {
}

MockFrameLease::MockFrameLease(MockFrameLease&& other) noexcept
    : pool_(std::move(other.pool_)), index_(other.index_) {
}

MockFrameLease::~MockFrameLease() {
    if (pool_) {
        relinquish({});
    }
}

const MockFrame& MockFrameLease::frame() const {
    assert(pool_);
    return pool_->slots_[index_]->frame;
}

void MockFrameLease::mark_submitted() {
    assert(pool_);
    // The owner does not inspect unused or submitted frame data. Only the
    // retirement state is shared with the polling worker.
    const std::lock_guard lock(pool_->mutex_);
    auto& state = pool_->slots_[index_]->state;
    assert(state == MockPool::State::unused);
    state = MockPool::State::submitted;
}

void MockFrameLease::return_unused() && {
    assert(pool_ && pool_->slots_[index_]->state == MockPool::State::unused);
    relinquish({});
}

MockFrameLease::PassFence MockFrameLease::fence_after_pass() {
    assert(pool_ && pool_->slots_[index_]->state == MockPool::State::submitted);
    auto& probe = *pool_->slots_[index_]->probe;
    const auto pass = ++probe.passes;
    if (probe.fail_next_fence.exchange(false)) {
        return {};
    }
    if (probe.auto_signal.load()) {
        probe.completed_pass.store(pass);
    }
    return PassFence(pass);
}

void MockFrameLease::retire(PassFence fence) && {
    assert(pool_ && pool_->slots_[index_]->state == MockPool::State::submitted && fence);
    relinquish(fence);
}

void MockFrameLease::relinquish(PassFence fence) {
    auto pool = std::move(pool_);
    pool->relinquish(index_, fence);
}

std::shared_ptr<MockPool> MockPool::create() {
    return std::shared_ptr<MockPool>(new MockPool);
}

std::variant<MockFrameLease, LeaseError> MockPool::acquire(MockFrame frame, std::shared_ptr<MockFrameProbe> probe) {
    assert(probe);
    if (!valid_layout(frame)) {
        return LeaseError::invalid_layout;
    }
    if (frame.siting != ChromaSiting::centered || frame.transfer != Transfer::sdr ||
        (frame.primaries != Primaries::bt601 && frame.primaries != Primaries::bt709) ||
        (frame.matrix != Matrix::unspecified && frame.matrix != Matrix::bt601 && frame.matrix != Matrix::bt709) ||
        (frame.range != Range::unspecified && frame.range != Range::limited && frame.range != Range::full)) {
        return LeaseError::colour_unsupported;
    }
    const std::lock_guard lock(mutex_);
    if (faulted_) {
        return LeaseError::generation_faulted;
    }
    for (std::size_t index = 0; index < slots_.size(); ++index) {
        if (!slots_[index]) {
            slots_[index] = std::make_unique<Allocation>(Allocation{std::move(frame), std::move(probe)});
            return MockFrameLease(shared_from_this(), index);
        }
    }
    return LeaseError::credits_exhausted;
}

void MockPool::relinquish(std::size_t index, MockFrameLease::PassFence fence) {
    const std::lock_guard lock(mutex_);
    auto& slot = slots_[index];
    if (slot->state == State::unused) {
        release(slot);
    } else if (fence) {
        slot->fence = fence;
        slot->state = State::retiring;
    } else {
        ++dropped_unfenced_;
        quarantine(*slot);
    }
}

void MockPool::poll_retirements() {
    const std::lock_guard lock(mutex_);
    for (auto& slot : slots_) {
        if (slot && slot->state == State::retiring) {
            auto& probe = *slot->probe;
            ++probe.polls;
            if (probe.fence_error.load()) {
                quarantine(*slot);
            } else if (probe.completed_pass.load() >= slot->fence.pass_) {
                release(slot);
            }
        }
    }
}

void MockPool::release(std::unique_ptr<Allocation>& slot) {
    auto probe = slot->probe;
    slot.reset();
    ++probe->releases;
}

void MockPool::quarantine(Allocation& allocation) {
    allocation.state = State::quarantined;
    faulted_ = true;
    ++allocation.probe->quarantines;
}

} // namespace aa::display::quick_video
