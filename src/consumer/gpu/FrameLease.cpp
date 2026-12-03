// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/FrameLease.hpp>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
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

bool ContextFinished::witness_valid(const ContextFinishWitness& witness) noexcept {
    return witness.context != 0 && witness.context_live && witness.context_current
        && witness.finish_returned_without_error && !witness.reset_reported;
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

std::optional<ContextFinished> FrameLease::finished(const ContextFinishWitness& witness) const {
    if (!pool_) {
        return std::nullopt;
    }
    return pool_->lease_finished(index_, token_, witness);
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

std::optional<ImportHold> FrameLease::hold_import() const {
    if (!pool_) {
        return std::nullopt;
    }
    const std::lock_guard lock{pool_->mutex_};
    ++pool_->import_holds_;
    return ImportHold{pool_};
}

void FrameLease::watch_fence(const SyncFd& fence) const {
    if (!pool_ || !pool_->deps_.fence_seen) {
        return;
    }
    auto duplicate = SyncFd::adopt(::fcntl(fence.get(), F_DUPFD_CLOEXEC, 0));
    if (!duplicate) {
        return;
    }
    const std::lock_guard lock{pool_->mutex_};
    if (pool_->watched_.size() >= CapturePool::kWatchedFences) {
        pool_->watched_.erase(pool_->watched_.begin());
    }
    pool_->watched_.emplace_back(frame_.identity, std::move(*duplicate));
}

void FrameLease::report_covered() const {
    if (pool_) {
        pool_->report_seen({frame_.identity});
    }
}

void ImportHold::release() && {
    if (auto pool = std::move(pool_)) {
        pool->import_released();
    }
}

// ---- CapturePool --------------------------------------------------------------

namespace {
// Pools are told apart by serial, never by address: a freed pool's address
// can be reused by the next one.
std::atomic<std::uint64_t> g_pool_serials{0};
} // namespace
//
// Ownership of requeues: a lease operation (usually on the render thread)
// only moves its buffer to `returning`. The decode owner's calls (acquire,
// poll, shutdown) turn `returning` into a QBUF, holding backend_mutex_ across
// the backend call, or into `idle` when the generation faulted or admission
// stopped in the meantime. So a fault always cancels returns not yet made,
// and shutdown never reclaims while a requeue is in flight.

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
    : config_(config), deps_(std::move(dependencies)), serial_(g_pool_serials.fetch_add(1) + 1) {
    slots_.reserve(buffers.size());
    for (QualifiedBuffer& buffer : buffers) {
        Slot slot;
        slot.buffer = std::move(buffer);
        slots_.push_back(std::move(slot));
    }
    fence_waits_ms_.reserve(std::min<std::size_t>(config_.fence_wait_samples, 4096));
}

CapturePool::~CapturePool() {
    if (reclaimed_) {
        return;
    }
    // No lease can be alive here (each holds the pool). Healthy exports are
    // closed once; exports a GPU or an unreleased import may still use are
    // handed on, never closed.
    std::vector<int> healthy;
    std::vector<int> unresolved;
    for (const Slot& slot : slots_) {
        const bool unsafe = import_holds_ != 0 || slot.owner == BufferOwner::retiring
            || slot.owner == BufferOwner::quarantined;
        for (const int fd : slot.buffer.distinct_fds) {
            auto& target = unsafe ? unresolved : healthy;
            if (std::find(target.begin(), target.end(), fd) == target.end()) {
                target.push_back(fd);
            }
        }
    }
    for (const int fd : healthy) {
        if (std::find(unresolved.begin(), unresolved.end(), fd) == unresolved.end()) {
            deps_.backend->close_fd(fd);
        }
    }
    if (!unresolved.empty() && deps_.keep_unresolved_exports) {
        deps_.keep_unresolved_exports(std::move(unresolved));
    }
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
    cancel_returns_locked();
}

void CapturePool::cancel_returns_locked() {
    // Returns not yet issued never reach a faulted or stopped handle. This
    // takes only mutex_, so it never waits behind a backend call in flight.
    for (Slot& slot : slots_) {
        if (slot.owner == BufferOwner::returning) {
            slot.owner = BufferOwner::idle;
        }
    }
}

void CapturePool::quarantine_locked(Slot& slot) {
    slot.owner = BufferOwner::quarantined;
    slot.lease = LeaseState::quarantined;
    slot.fence.reset();
    slot.token = 0;
    ++counters_.buffers_quarantined;
}

void CapturePool::give_back_locked(Slot& slot) {
    slot.fence.reset();
    slot.contexts.clear();
    slot.lease = LeaseState::unused;
    slot.token = 0;
    slot.owner = BufferOwner::returning;
}

void CapturePool::flush_returns_locked(Actions& actions) {
    for (Slot& slot : slots_) {
        if (slot.owner != BufferOwner::returning) {
            continue;
        }
        if (fault_ || !admitting_) {
            // §9: after a fault nothing is requeued; at shutdown the decode
            // owner tears the pool down instead.
            slot.owner = BufferOwner::idle;
            continue;
        }
        // Staged only: run() decides again, per return, right before its QBUF.
        actions.requeue.push_back(slot.buffer.index);
    }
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
    // Caller holds backend_mutex_, not mutex_. Each return crosses its own
    // admission boundary under mutex_: a fault or stop that arrived while an
    // earlier QBUF of the batch was blocked cancels this one (it stays idle and
    // is not counted). Only issued requeues are counted.
    for (const std::uint32_t index : actions.requeue) {
        {
            const std::lock_guard lock{mutex_};
            const auto slot = std::find_if(slots_.begin(), slots_.end(),
                                           [index](const Slot& candidate) { return candidate.buffer.index == index; });
            if (slot == slots_.end() || slot->owner != BufferOwner::returning) {
                continue;
            }
            if (fault_ || !admitting_) {
                slot->owner = BufferOwner::idle;
                continue;
            }
            slot->owner = BufferOwner::decoder;
            ++counters_.requeues;
        }
        deps_.backend->requeue(index);
    }
    for (const int fd : actions.close) {
        deps_.backend->close_fd(fd);
    }
    report_seen(actions.seen);
}

void CapturePool::report_seen(const std::vector<FrameIdentity>& seen) const {
    if (!deps_.fence_seen) {
        return;
    }
    const Clock::time_point now = deps_.now();
    for (const FrameIdentity& identity : seen) {
        deps_.fence_seen(identity, now);
    }
}

void CapturePool::poll_watched_locked(Actions& actions) {
    for (auto it = watched_.begin(); it != watched_.end();) {
        const FenceStatus status = deps_.fences->poll(it->second.get());
        if (status == FenceStatus::pending) {
            ++it;
            continue;
        }
        // An errored fence is the lease's retirement to judge, not seen.
        if (status == FenceStatus::signalled) {
            actions.seen.push_back(it->first);
        }
        it = watched_.erase(it);
    }
}

void CapturePool::import_released() {
    const std::lock_guard lock{mutex_};
    if (import_holds_ != 0) {
        --import_holds_;
    }
}

std::variant<FrameLease, Refusal> CapturePool::acquire(const FrameIdentity& identity, const ResolvedColour& colour) {
    std::variant<FrameLease, Refusal> result{std::in_place_type<Refusal>,
                                             Refusal{GpuRefusal::generation_faulted, "unknown_buffer"}};
    std::unique_lock backend_lock{backend_mutex_, std::defer_lock};
    if (!backend_lock.try_lock_for(config_.backend_wait)) {
        const std::lock_guard lock{mutex_};
        fault_locked(Refusal{GpuRefusal::generation_faulted, "backend_call_blocked"});
        for (Slot& slot : slots_) {
            if (slot.buffer.index == identity.buffer_index && slot.owner == BufferOwner::decoder) {
                slot.owner = BufferOwner::idle; // the dequeued buffer is never requeued
            }
        }
        result.emplace<Refusal>(Refusal{GpuRefusal::generation_faulted, "backend_call_blocked"});
        return result;
    }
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
            flush_returns_locked(actions);
            return result;
        }
        Slot& slot = *found;
        if (slot.owner != BufferOwner::decoder) {
            // The decoder handed out a buffer the pool does not consider
            // queued: never alias a live lease.
            fault_locked(Refusal{GpuRefusal::generation_faulted, "buffer_not_with_decoder"});
            flush_returns_locked(actions);
            result.emplace<Refusal>(Refusal{GpuRefusal::generation_faulted, "buffer_not_with_decoder"});
            return result;
        }
        if (!fault_ && colour_ && *colour_ != colour) {
            fault_locked(Refusal{GpuRefusal::colour_unsupported, "colour_changed"});
        }
        if (fault_) {
            slot.owner = BufferOwner::idle;
            flush_returns_locked(actions);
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
            give_back_locked(slot);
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
        flush_returns_locked(actions);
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
    const std::uint64_t submission = ++slot->submissions;
    const auto found = std::find_if(slot->contexts.begin(), slot->contexts.end(),
                                    [context](const auto& entry) { return entry.first == context; });
    if (found == slot->contexts.end()) {
        slot->contexts.emplace_back(context, submission);
    } else {
        found->second = submission;
    }
}

std::optional<ContextFinished> CapturePool::lease_finished(std::uint32_t index, std::uint64_t token,
                                                           const ContextFinishWitness& witness) {
    if (!ContextFinished::witness_valid(witness)) {
        return std::nullopt;
    }
    const std::lock_guard lock{mutex_};
    Slot* slot = slot_for(index, token);
    if (slot == nullptr) {
        return std::nullopt;
    }
    std::uint64_t submission = 0;
    for (const auto& [context, latest] : slot->contexts) {
        if (context == witness.context) {
            submission = latest;
        }
    }
    return ContextFinished{witness.context, serial_, index, token, submission};
}

void CapturePool::lease_return_unused(std::uint32_t index, std::uint64_t token) {
    const std::lock_guard lock{mutex_};
    Slot* slot = slot_for(index, token);
    if (slot == nullptr) {
        return;
    }
    if (slot->lease == LeaseState::unused) {
        give_back_locked(*slot);
    } else {
        ++counters_.lease_misuse;
        ++counters_.lease_dropped_unfenced;
        quarantine_locked(*slot);
        fault_locked(Refusal{GpuRefusal::generation_faulted, "lease_dropped_unfenced"});
    }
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
    const std::lock_guard lock{mutex_};
    Slot* slot = slot_for(index, token);
    if (slot == nullptr) {
        return;
    }
    // Each participating context needs a proof taken from this lease after
    // its latest submission there. A proof from before a redraw, or from
    // another lease or pool, covers nothing.
    const bool covered = std::all_of(slot->contexts.begin(), slot->contexts.end(), [&](const auto& entry) {
        return std::any_of(proofs.begin(), proofs.end(), [&](const ContextFinished& proof) {
            return proof.pool_ == serial_ && proof.index_ == index && proof.token_ == token
                && proof.context_ == entry.first && proof.submission_ == entry.second;
        });
    });
    if (covered) {
        counters_.context_proofs += proofs.size();
        give_back_locked(*slot);
    } else {
        quarantine_locked(*slot);
        fault_locked(Refusal{GpuRefusal::generation_faulted, "context_proof_missing"});
    }
}

void CapturePool::lease_dropped(std::uint32_t index, std::uint64_t token) {
    const std::lock_guard lock{mutex_};
    Slot* slot = slot_for(index, token);
    if (slot == nullptr) {
        return;
    }
    if (slot->lease == LeaseState::unused) {
        give_back_locked(*slot);
    } else {
        ++counters_.lease_dropped_unfenced;
        quarantine_locked(*slot);
        fault_locked(Refusal{GpuRefusal::generation_faulted, "lease_dropped_unfenced"});
    }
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

void CapturePool::poll_fences_locked() {
    const Clock::time_point now = deps_.now();
    for (Slot& slot : slots_) {
        if (slot.owner != BufferOwner::retiring || !slot.fence) {
            continue;
        }
        switch (deps_.fences->poll(slot.fence->get())) {
        case FenceStatus::signalled: {
            const double waited = std::chrono::duration<double, std::milli>(now - slot.retire_started).count();
            if (config_.fence_wait_samples != 0) {
                if (fence_waits_ms_.size() < config_.fence_wait_samples) {
                    fence_waits_ms_.push_back(waited);
                } else {
                    fence_waits_ms_[fence_wait_next_ % config_.fence_wait_samples] = waited;
                }
                ++fence_wait_next_;
            }
            give_back_locked(slot);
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

void CapturePool::poll() {
    const std::unique_lock backend_lock{backend_mutex_, std::try_to_lock};
    Actions actions;
    {
        const std::lock_guard lock{mutex_};
        poll_watched_locked(actions);
        poll_fences_locked();
        // Returns are decided only after every fence of this pass is seen, so
        // a fault found later in the pass cancels them. With a backend call in
        // flight they stay `returning` for the next owner call.
        if (backend_lock.owns_lock()) {
            flush_returns_locked(actions);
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
    cancel_returns_locked();
}

CapturePool::Teardown CapturePool::shutdown(Clock::time_point deadline) {
    stop_admission(); // first, and without waiting for a backend call
    // Waits for any decode-owner call still making backend calls, never past
    // the deadline (#297 F2).
    std::unique_lock backend_lock{backend_mutex_, std::defer_lock};
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - deps_.now());
    if (!backend_lock.try_lock_for(std::max(remaining, std::chrono::milliseconds{0}))) {
        return Teardown::restart_required;
    }
    Actions actions;
    Teardown result = Teardown::pending;
    {
        const std::lock_guard lock{mutex_};
        admitting_ = false; // first: nothing signalled from here on is requeued
        cancel_returns_locked();
        if (reclaimed_) {
            return Teardown::reclaimed;
        }
        poll_watched_locked(actions);
        poll_fences_locked();
        flush_returns_locked(actions); // only cancels: admission is stopped
        // §9: import ownership resolves with the render side's release.
        bool unresolved = import_holds_ != 0;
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
