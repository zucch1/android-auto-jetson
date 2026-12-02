// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/FrameLease.hpp>

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace aa::consumer::gpu {

// ---- SyncFd / ContextFinished ------------------------------------------------

std::optional<SyncFd> SyncFd::adopt(int fd) noexcept {
    if (fd < 0) {
        return std::nullopt;
    }
    return SyncFd{fd};
}

SyncFd::SyncFd(SyncFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

SyncFd& SyncFd::operator=(SyncFd&& other) noexcept {
    if (this != &other) {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

SyncFd::~SyncFd() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

std::optional<ContextFinished> ContextFinished::attest(const ContextFinishWitness& witness) noexcept {
    if (witness.context == 0 || !witness.context_live || !witness.context_current
        || !witness.finish_returned_without_error || witness.reset_reported) {
        return std::nullopt;
    }
    return ContextFinished{witness.context};
}

// ---- FrameLease ---------------------------------------------------------------

FrameLease::FrameLease(std::shared_ptr<CapturePool> pool, std::uint32_t index, std::uint64_t token, GpuFrame frame)
    : pool_(std::move(pool)), index_(index), token_(token), frame_(frame) {}

FrameLease::FrameLease(FrameLease&& other) noexcept
    : pool_(std::move(other.pool_)), index_(other.index_), token_(other.token_), frame_(other.frame_) {
    other.pool_.reset();
}

FrameLease::~FrameLease() {
    if (pool_) {
        pool_->lease_dropped(index_, token_);
    }
}

void FrameLease::mark_submitted(GraphicsContextId context) {
    if (pool_) {
        pool_->lease_mark_submitted(index_, token_, context);
    }
}

void FrameLease::return_unused() && {
    if (auto pool = std::move(pool_)) {
        pool->lease_return_unused(index_, token_);
    }
}

void FrameLease::retire(SyncFd covering_all_use) && {
    if (auto pool = std::move(pool_)) {
        pool->lease_retire_fence(index_, token_, std::move(covering_all_use));
    }
}

void FrameLease::retire(ContextFinished proof) && {
    std::vector<ContextFinished> proofs;
    proofs.push_back(proof);
    std::move(*this).retire(std::move(proofs));
}

void FrameLease::retire(std::vector<ContextFinished> proofs) && {
    if (auto pool = std::move(pool_)) {
        pool->lease_retire_proofs(index_, token_, std::move(proofs));
    }
}

void FrameLease::report_import(bool ok) {
    if (pool_) {
        pool_->lease_import(index_, token_, ok);
    }
}

// ---- CapturePool --------------------------------------------------------------

std::shared_ptr<CapturePool> CapturePool::create(CapturePoolConfig config, std::vector<QualifiedBuffer> buffers,
                                                 Dependencies dependencies) {
    if (buffers.empty() || !dependencies.backend || !dependencies.fences || !dependencies.now || config.credits == 0
        || config.import_failure_limit == 0) {
        return nullptr;
    }
    return std::make_shared<CapturePool>(Private{}, config, std::move(buffers), std::move(dependencies));
}

CapturePool::CapturePool(Private, CapturePoolConfig config, std::vector<QualifiedBuffer> buffers,
                         Dependencies dependencies)
    : config_(config), deps_(std::move(dependencies)) {
    slots_.reserve(buffers.size());
    for (QualifiedBuffer& buffer : buffers) {
        Slot slot;
        slot.buffer = std::move(buffer);
        slots_.push_back(std::move(slot));
    }
    fence_waits_ms_.reserve(std::min<std::size_t>(config_.fence_wait_samples, 4096));
}

CapturePool::Slot* CapturePool::slot_for(std::uint32_t index, std::uint64_t token) {
    for (Slot& slot : slots_) {
        if (slot.buffer.index == index && slot.token == token && token != 0 && slot.owner == BufferOwner::presenter) {
            return &slot;
        }
    }
    return nullptr;
}

void CapturePool::fault_locked(Refusal cause) {
    if (!fault_) {
        fault_ = std::move(cause);
    }
}

void CapturePool::quarantine_locked(Slot& slot) {
    slot.owner = BufferOwner::quarantined;
    slot.lease = LeaseState::quarantined;
    slot.fence.reset();
    slot.token = 0;
    ++counters_.buffers_quarantined;
}

void CapturePool::give_back_locked(Slot& slot, Actions& actions) {
    slot.fence.reset();
    slot.contexts.clear();
    slot.lease = LeaseState::unused;
    slot.token = 0;
    if (fault_ || !admitting_) {
        // §9: after a fault nothing is requeued; at shutdown the decode owner
        // tears the pool down instead.
        slot.owner = BufferOwner::idle;
        return;
    }
    slot.owner = BufferOwner::decoder;
    actions.requeue.push_back(slot.buffer.index);
    ++counters_.requeues;
}

void CapturePool::note_outstanding_locked() {
    std::uint64_t outstanding = 0;
    for (const Slot& slot : slots_) {
        if (slot.owner == BufferOwner::presenter || slot.owner == BufferOwner::retiring
            || slot.owner == BufferOwner::quarantined) {
            ++outstanding;
        }
    }
    counters_.leases_outstanding_max = std::max(counters_.leases_outstanding_max, outstanding);
}

std::uint64_t CapturePool::retired_bytes_locked() const {
    std::uint64_t bytes = 0;
    for (const Slot& slot : slots_) {
        if (slot.owner == BufferOwner::retiring || slot.owner == BufferOwner::quarantined) {
            bytes += slot.buffer.allocation_size;
        }
    }
    return bytes;
}

void CapturePool::run(const Actions& actions) {
    for (const std::uint32_t index : actions.requeue) {
        deps_.backend->requeue(index);
    }
    for (const int fd : actions.close) {
        deps_.backend->close_fd(fd);
    }
}

std::variant<FrameLease, Refusal> CapturePool::acquire(const FrameIdentity& identity, const ResolvedColour& colour) {
    std::variant<FrameLease, Refusal> result{std::in_place_type<Refusal>,
                                             Refusal{GpuRefusal::generation_faulted, "unknown_buffer"}};
    Actions actions;
    {
        const std::lock_guard lock{mutex_};
        if (identity.capture_generation != config_.capture_generation || identity.stream_id != config_.stream_id) {
            result.emplace<Refusal>(Refusal{GpuRefusal::invalid_descriptor, "identity_mismatch"});
            return result;
        }
        const auto found = std::find_if(slots_.begin(), slots_.end(),
                                        [&](const Slot& slot) { return slot.buffer.index == identity.buffer_index; });
        if (found == slots_.end()) {
            fault_locked(Refusal{GpuRefusal::generation_faulted, "unknown_buffer"});
            return result;
        }
        Slot& slot = *found;
        if (slot.owner != BufferOwner::decoder) {
            // The decoder handed out a buffer the pool does not consider
            // queued: never alias a live lease.
            fault_locked(Refusal{GpuRefusal::generation_faulted, "buffer_not_with_decoder"});
            result.emplace<Refusal>(Refusal{GpuRefusal::generation_faulted, "buffer_not_with_decoder"});
            return result;
        }
        if (!fault_ && colour_ && *colour_ != colour) {
            fault_locked(Refusal{GpuRefusal::colour_unsupported, "colour_changed"});
        }
        if (fault_) {
            slot.owner = BufferOwner::idle;
            result.emplace<Refusal>(Refusal{GpuRefusal::generation_faulted, fault_->cause});
            return result;
        }
        if (!admitting_) {
            slot.owner = BufferOwner::idle;
            result.emplace<Refusal>(Refusal{GpuRefusal::generation_faulted, "admission_stopped"});
            return result;
        }
        colour_ = colour;
        std::uint32_t outstanding = 0;
        for (const Slot& other : slots_) {
            if (other.owner == BufferOwner::presenter || other.owner == BufferOwner::retiring
                || other.owner == BufferOwner::quarantined) {
                ++outstanding;
            }
        }
        if (outstanding >= config_.credits) {
            ++counters_.credits_exhausted;
            ++counters_.dropped_unsampled;
            give_back_locked(slot, actions);
            result.emplace<Refusal>(Refusal{GpuRefusal::credits_exhausted, "presenter_credits"});
        } else {
            slot.owner = BufferOwner::presenter;
            slot.lease = LeaseState::unused;
            slot.contexts.clear();
            slot.token = next_token_++;
            GpuFrame frame = slot.buffer.layout;
            frame.colour = colour;
            frame.identity = identity;
            ++counters_.leases_acquired;
            note_outstanding_locked();
            result.emplace<FrameLease>(FrameLease{shared_from_this(), slot.buffer.index, slot.token, frame});
        }
    }
    run(actions);
    return result;
}

void CapturePool::lease_mark_submitted(std::uint32_t index, std::uint64_t token, GraphicsContextId context) {
    const std::lock_guard lock{mutex_};
    Slot* slot = slot_for(index, token);
    if (slot == nullptr) {
        return;
    }
    slot->lease = LeaseState::submitted;
    if (std::find(slot->contexts.begin(), slot->contexts.end(), context) == slot->contexts.end()) {
        slot->contexts.push_back(context);
    }
}

void CapturePool::lease_return_unused(std::uint32_t index, std::uint64_t token) {
    Actions actions;
    {
        const std::lock_guard lock{mutex_};
        Slot* slot = slot_for(index, token);
        if (slot == nullptr) {
            return;
        }
        if (slot->lease == LeaseState::unused) {
            give_back_locked(*slot, actions);
        } else {
            ++counters_.lease_misuse;
            ++counters_.lease_dropped_unfenced;
            quarantine_locked(*slot);
            fault_locked(Refusal{GpuRefusal::generation_faulted, "lease_dropped_unfenced"});
        }
    }
    run(actions);
}

void CapturePool::lease_retire_fence(std::uint32_t index, std::uint64_t token, SyncFd fence) {
    const std::lock_guard lock{mutex_};
    Slot* slot = slot_for(index, token);
    if (slot == nullptr) {
        return;
    }
    slot->owner = BufferOwner::retiring;
    slot->lease = LeaseState::retiring;
    slot->fence.emplace(std::move(fence));
    slot->retire_started = deps_.now();
    note_outstanding_locked();
}

void CapturePool::lease_retire_proofs(std::uint32_t index, std::uint64_t token, std::vector<ContextFinished> proofs) {
    Actions actions;
    {
        const std::lock_guard lock{mutex_};
        Slot* slot = slot_for(index, token);
        if (slot == nullptr) {
            return;
        }
        const bool covered = std::all_of(slot->contexts.begin(), slot->contexts.end(), [&](GraphicsContextId context) {
            return std::any_of(proofs.begin(), proofs.end(),
                               [context](const ContextFinished& proof) { return proof.context() == context; });
        });
        if (covered) {
            counters_.context_proofs += proofs.size();
            give_back_locked(*slot, actions);
        } else {
            quarantine_locked(*slot);
            fault_locked(Refusal{GpuRefusal::generation_faulted, "context_proof_missing"});
        }
    }
    run(actions);
}

void CapturePool::lease_dropped(std::uint32_t index, std::uint64_t token) {
    Actions actions;
    {
        const std::lock_guard lock{mutex_};
        Slot* slot = slot_for(index, token);
        if (slot == nullptr) {
            return;
        }
        if (slot->lease == LeaseState::unused) {
            give_back_locked(*slot, actions);
        } else {
            ++counters_.lease_dropped_unfenced;
            quarantine_locked(*slot);
            fault_locked(Refusal{GpuRefusal::generation_faulted, "lease_dropped_unfenced"});
        }
    }
    run(actions);
}

void CapturePool::lease_import(std::uint32_t index, std::uint64_t token, bool ok) {
    const std::lock_guard lock{mutex_};
    Slot* slot = slot_for(index, token);
    if (slot == nullptr) {
        return;
    }
    if (ok) {
        slot->consecutive_import_failures = 0;
        return;
    }
    ++counters_.import_failures;
    if (++slot->consecutive_import_failures >= config_.import_failure_limit) {
        fault_locked(Refusal{GpuRefusal::import_failed, "consecutive_import_failures"});
    }
}

void CapturePool::poll() {
    Actions actions;
    {
        const std::lock_guard lock{mutex_};
        const Clock::time_point now = deps_.now();
        for (Slot& slot : slots_) {
            if (slot.owner != BufferOwner::retiring || !slot.fence) {
                continue;
            }
            switch (deps_.fences->poll(slot.fence->get())) {
            case FenceStatus::signalled: {
                const double waited =
                    std::chrono::duration<double, std::milli>(now - slot.retire_started).count();
                if (config_.fence_wait_samples != 0) {
                    if (fence_waits_ms_.size() < config_.fence_wait_samples) {
                        fence_waits_ms_.push_back(waited);
                    } else {
                        fence_waits_ms_[fence_wait_next_ % config_.fence_wait_samples] = waited;
                    }
                    ++fence_wait_next_;
                }
                give_back_locked(slot, actions);
                break;
            }
            case FenceStatus::pending:
                if (now - slot.retire_started >= config_.fence_timeout) {
                    ++counters_.fence_timeouts;
                    quarantine_locked(slot);
                    fault_locked(Refusal{GpuRefusal::generation_faulted, "fence_timeout"});
                }
                break;
            case FenceStatus::error:
                ++counters_.fences_errored;
                quarantine_locked(slot);
                fault_locked(Refusal{GpuRefusal::generation_faulted, "fence_error"});
                break;
            case FenceStatus::invalid:
                ++counters_.fences_errored;
                quarantine_locked(slot);
                fault_locked(Refusal{GpuRefusal::generation_faulted, "fence_invalid"});
                break;
            }
        }
    }
    run(actions);
}

void CapturePool::fault_generation(Refusal cause) {
    const std::lock_guard lock{mutex_};
    fault_locked(std::move(cause));
}

std::optional<Refusal> CapturePool::fault() const {
    const std::lock_guard lock{mutex_};
    return fault_;
}

void CapturePool::stop_admission() {
    const std::lock_guard lock{mutex_};
    admitting_ = false;
}

CapturePool::Teardown CapturePool::shutdown(Clock::time_point deadline) {
    poll();
    Actions actions;
    Teardown result = Teardown::pending;
    {
        const std::lock_guard lock{mutex_};
        admitting_ = false;
        if (reclaimed_) {
            return Teardown::reclaimed;
        }
        bool unresolved = false;
        bool quarantined = false;
        for (const Slot& slot : slots_) {
            unresolved = unresolved || slot.owner == BufferOwner::presenter || slot.owner == BufferOwner::retiring;
            quarantined = quarantined || slot.owner == BufferOwner::quarantined;
        }
        if (!unresolved && !quarantined) {
            for (const Slot& slot : slots_) {
                for (const int fd : slot.buffer.distinct_fds) {
                    if (std::find(actions.close.begin(), actions.close.end(), fd) == actions.close.end()) {
                        actions.close.push_back(fd);
                    }
                }
            }
            reclaimed_ = true;
            result = Teardown::reclaimed;
        } else if (quarantined || deps_.now() >= deadline) {
            result = Teardown::restart_required;
        }
    }
    run(actions);
    return result;
}

PoolCounters CapturePool::counters() const {
    const std::lock_guard lock{mutex_};
    PoolCounters counters = counters_;
    counters.retired_bytes = retired_bytes_locked();
    if (!fence_waits_ms_.empty()) {
        std::vector<double> sorted = fence_waits_ms_;
        std::sort(sorted.begin(), sorted.end());
        const auto rank = [&sorted](double percentile) {
            const auto position = static_cast<std::size_t>(std::ceil(percentile * static_cast<double>(sorted.size())));
            return sorted[std::clamp<std::size_t>(position, 1, sorted.size()) - 1];
        };
        counters.fence_wait_ms_p50 = rank(0.50);
        counters.fence_wait_ms_p99 = rank(0.99);
    }
    return counters;
}

std::optional<BufferOwner> CapturePool::owner_of(std::uint32_t buffer_index) const {
    const std::lock_guard lock{mutex_};
    for (const Slot& slot : slots_) {
        if (slot.buffer.index == buffer_index) {
            return slot.owner;
        }
    }
    return std::nullopt;
}

std::uint64_t CapturePool::total_bytes() const noexcept {
    std::uint64_t bytes = 0;
    for (const Slot& slot : slots_) {
        bytes += slot.buffer.allocation_size;
    }
    return bytes;
}

} // namespace aa::consumer::gpu
