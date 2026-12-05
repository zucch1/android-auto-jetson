// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/FrameDescriptor.hpp>
#include <aa/consumer/gpu/LayoutAllowlist.hpp>
#include <aa/consumer/gpu/VideoPath.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <variant>
#include <vector>

namespace aa::consumer::gpu {

using Clock = std::chrono::steady_clock;

// An owning sync_file fd (§2). A live SyncFd never holds -1; a moved-from
// one is empty and closes nothing.
class SyncFd final {
public:
    [[nodiscard]] static std::optional<SyncFd> adopt(int fd) noexcept;
    SyncFd(SyncFd&& other) noexcept;
    SyncFd& operator=(SyncFd&& other) noexcept;
    SyncFd(const SyncFd&) = delete;
    SyncFd& operator=(const SyncFd&) = delete;
    ~SyncFd();

    [[nodiscard]] int get() const noexcept { return fd_; }

private:
    explicit SyncFd(int fd) noexcept : fd_(fd) {}
    int fd_{-1};
};

using GraphicsContextId = std::uint64_t; // 0 is never a context

// What the presentation library observed when it finished a context. The
// consumer library includes no GL header, so the presenter reports facts and
// this type decides whether they are proof (§4 "No proof without a live
// context").
struct ContextFinishWitness final {
    GraphicsContextId context{};
    bool context_live{};
    bool context_current{};
    bool finish_returned_without_error{};
    bool reset_reported{};
};

// Proof that glFinish returned without error on a live, current context with
// no reset reported. A lost, absent or wedged context gives no proof.
//
// A proof is bound to one lease and to the latest submission of that lease
// on its context at the time it was taken (FrameLease::finished). A later
// submission on that context (a redraw) makes it stale, and it never covers
// another lease.
class ContextFinished final {
public:
    [[nodiscard]] static bool witness_valid(const ContextFinishWitness& witness) noexcept;
    [[nodiscard]] GraphicsContextId context() const noexcept { return context_; }

private:
    friend class CapturePool;
    ContextFinished(GraphicsContextId context, std::uint64_t pool, std::uint32_t index, std::uint64_t token,
                    std::uint64_t submission) noexcept
        : context_(context), pool_(pool), index_(index), token_(token), submission_(submission) {}
    GraphicsContextId context_;
    std::uint64_t pool_; // pool serial, never an address
    std::uint32_t index_;
    std::uint64_t token_;
    std::uint64_t submission_;
};

// §4 "Fence wait": only a positive sync_file status is signalled. An error
// status or an invalid fd is never signalled.
enum class FenceStatus : std::uint8_t { signalled, pending, error, invalid };

class FenceProbe {
public:
    virtual ~FenceProbe() = default;
    // Must not block. EINTR is retried by the implementation.
    [[nodiscard]] virtual FenceStatus poll(int fd) = 0;
};

// SYNC_IOC_FILE_INFO on a Linux sync_file (public UAPI, linux/sync_file.h).
[[nodiscard]] std::shared_ptr<FenceProbe> make_sync_file_probe();

// The decode owner's side of a capture pool. Route A's V4L2 adapter
// implements it in PR 4b; tests use fakes.
class PoolBackend {
public:
    virtual ~PoolBackend() = default;
    // Give a dequeued buffer back to the decoder (QBUF). Called at most once
    // per dequeue, only from the decode owner's calls (acquire, poll,
    // shutdown), never from a lease operation on the render thread.
    virtual void requeue(std::uint32_t buffer_index) = 0;
    // Close one exported fd, once per distinct fd. Called from shutdown()
    // when the pool is reclaimed, and from ~CapturePool for an unreclaimed
    // pool's healthy exports. The destructor runs wherever the last reference
    // goes, which can be the render thread dropping its final lease, so the
    // implementation must be safe on any thread and must not block on the
    // decode owner. Exports still retiring or quarantined are never closed
    // here; they go to Dependencies::keep_unresolved_exports (same thread rules).
    virtual void close_fd(int fd) = 0;
};

enum class LeaseState : std::uint8_t { unused, submitted, retiring, quarantined };

// Where a pool buffer is. `returning`: released by the presenter, waiting for
// the decode owner to requeue it; cancelled to `idle` if the generation faults
// or admission stops first. `idle`: owned by the pool and never requeued.
enum class BufferOwner : std::uint8_t { decoder, presenter, returning, retiring, quarantined, idle };

// §6 counters for one pool.
struct PoolCounters final {
    std::uint64_t leases_acquired{};
    std::uint64_t credits_exhausted{};
    std::uint64_t dropped_unsampled{};
    std::uint64_t leases_outstanding_max{};
    std::uint64_t requeues{};
    std::uint64_t fence_timeouts{};
    std::uint64_t fences_errored{};
    std::uint64_t buffers_quarantined{};
    std::uint64_t retired_bytes{}; // bytes now retiring or quarantined
    std::uint64_t import_failures{};
    std::uint64_t lease_dropped_unfenced{};
    std::uint64_t lease_misuse{};
    std::uint64_t context_proofs{};
    std::optional<double> fence_wait_ms_p50{};
    std::optional<double> fence_wait_ms_p99{};
};

struct CapturePoolConfig final {
    std::uint64_t stream_id{};
    std::uint64_t capture_generation{};
    std::uint32_t credits{kPresenterCredits};
    std::chrono::milliseconds fence_timeout{500};
    // #297 F2: the longest an owner call waits behind another backend call
    // (a stuck QBUF) before faulting the generation.
    std::chrono::milliseconds backend_wait{500};
    std::size_t fence_wait_samples{1024}; // finite bound (§6)
    std::uint32_t import_failure_limit{3};
};

class CapturePool;

// §9 steps 3-4: held by whoever imported allocations of a pool into a graphics
// API. The pool is not reclaimed, so its exports are not closed, until the hold
// is released: after GPU completion and after the imports are destroyed. A hold
// dropped unreleased holds for good.
class ImportHold final {
public:
    ImportHold(ImportHold&&) noexcept = default;
    ImportHold& operator=(ImportHold&&) = delete;
    ImportHold(const ImportHold&) = delete;
    ImportHold& operator=(const ImportHold&) = delete;
    ~ImportHold() = default;
    void release() &&;

private:
    friend class FrameLease;
    explicit ImportHold(std::shared_ptr<CapturePool> pool) noexcept : pool_(std::move(pool)) {}
    std::shared_ptr<CapturePool> pool_;
};

// Move-only; owns the buffer until it is retired (§2, §4).
class FrameLease final {
public:
    FrameLease(FrameLease&& other) noexcept;
    FrameLease& operator=(FrameLease&&) = delete;
    FrameLease(const FrameLease&) = delete;
    FrameLease& operator=(const FrameLease&) = delete;
    ~FrameLease(); // unused: returned. submitted: quarantined, generation faulted

    [[nodiscard]] const GpuFrame& frame() const noexcept { return frame_; }

    // unused -> submitted, before ANY call that can enqueue GPU work on
    // `context`: EGLImage creation or binding, texture specification, a draw,
    // also when that call then fails. Each context that touches the
    // allocation is recorded; ContextFinished retirement needs one per context.
    void mark_submitted(GraphicsContextId context);

    // Legal only while unused. Misuse is counted and handled like a drop
    // without retirement: the buffer is quarantined.
    void return_unused() &&;

    // submitted -> retiring. The fence covers every use on every context.
    void retire(SyncFd covering_all_use) &&;
    // Proof for `witness.context`, bound to this lease's latest submission on
    // it. Call only after glFinish returned on that context (see the witness).
    [[nodiscard]] std::optional<ContextFinished> finished(const ContextFinishWitness& witness) const;

    // submitted -> retired. One current proof per participating context.
    void retire(ContextFinished proof) &&;
    void retire(std::vector<ContextFinished> proofs) &&;

    // §4 "Bindings": a failed import is never cached; three consecutive
    // failures on this allocation fault the generation (`import_failed`).
    void report_import(bool ok);

    // Nothing for a moved-from lease.
    [[nodiscard]] std::optional<ImportHold> hold_import() const;
    // §11 `fence_seen`: the pool polls its own duplicate of the fence after a
    // pass that sampled this lease, and reports when it signals. Best effort:
    // nothing is reported, and nothing records the omission, if the fence
    // cannot be duplicated, ends in an error, is pushed out by newer ones
    // (16 are watched) or is still pending when polling stops.
    void watch_fence(const SyncFd& fence) const;
    // The same observation where a glFinish proof covers the pass.
    void report_covered() const;

private:
    friend class CapturePool;
    FrameLease(std::shared_ptr<CapturePool> pool, std::uint32_t index, std::uint64_t token, GpuFrame frame);

    std::shared_ptr<CapturePool> pool_;
    std::uint32_t index_{};
    std::uint64_t token_{};
    GpuFrame frame_{};
};

// One capture generation's buffers (§4, §6, §9). Thread-safe: leases may be
// retired or dropped on the render thread while the decode worker acquires
// and polls. Backend calls are made without the pool lock held.
class CapturePool final : public std::enable_shared_from_this<CapturePool> {
public:
    struct Dependencies {
        std::shared_ptr<PoolBackend> backend;
        std::shared_ptr<FenceProbe> fences;
        std::function<Clock::time_point()> now{[] { return Clock::now(); }};
        // Receives the exports of buffers still unresolved (retiring or
        // quarantined) when an unreclaimed pool is destroyed: the owner of
        // fault recovery keeps them. Healthy exports are closed by the pool.
        std::function<void(std::vector<int>)> keep_unresolved_exports{};
        // A watched or covered pass of a lease was observed complete (any
        // thread; must not block).
        std::function<void(const FrameIdentity&, Clock::time_point)> fence_seen{};
    };

    [[nodiscard]] static std::shared_ptr<CapturePool> create(CapturePoolConfig config,
                                                             std::vector<QualifiedBuffer> buffers,
                                                             Dependencies dependencies);

    // The backend dequeued `identity.buffer_index` with a decoded picture.
    // At the credit cap the picture is dropped unsampled, requeued and
    // counted (§6). After a fault the buffer stays with the pool, idle.
    // Waits at most backend_wait for another backend call in flight; past it
    // the generation faults (`backend_call_blocked`).
    [[nodiscard]] std::variant<FrameLease, Refusal> acquire(const FrameIdentity& identity,
                                                            const ResolvedColour& colour);

    // Off the GUI and render threads: polls retiring fences, requeues
    // signalled buffers, quarantines errored and timed-out ones. Never blocks:
    // while another backend call is in flight, returns wait for the next call.
    void poll();

    // Decoder error, watchdog or stream-change fault from the owner (§9).
    void fault_generation(Refusal cause);
    [[nodiscard]] std::optional<Refusal> fault() const;

    void stop_admission();

    enum class Teardown : std::uint8_t { pending, reclaimed, restart_required };
    // §9 healthy shutdown, steps 3-4 from the pool's side. Call until it is
    // not `pending`. `reclaimed`: every presenter use resolved and each
    // distinct fd closed exactly once. Past `deadline` with work unresolved,
    // or with quarantined buffers (unsafe resources are kept), it is
    // `restart_required`. A backend call still in flight at `deadline` is
    // `restart_required` too (#297 F2): shutdown never waits past it.
    [[nodiscard]] Teardown shutdown(Clock::time_point deadline);

    [[nodiscard]] PoolCounters counters() const;
    [[nodiscard]] std::optional<BufferOwner> owner_of(std::uint32_t buffer_index) const;
    [[nodiscard]] std::uint64_t capture_generation() const noexcept { return config_.capture_generation; }
    [[nodiscard]] std::uint64_t total_bytes() const noexcept;

    // Opaque construction token: only create() builds a pool.
    struct Private {
        explicit Private() = default;
    };
    CapturePool(Private, CapturePoolConfig config, std::vector<QualifiedBuffer> buffers, Dependencies dependencies);
    CapturePool(const CapturePool&) = delete;
    CapturePool& operator=(const CapturePool&) = delete;
    // Not reclaimed by shutdown(): closes each distinct export of every
    // resolved buffer once, and hands unresolved exports to
    // keep_unresolved_exports.
    ~CapturePool();

private:
    friend class FrameLease;
    friend class ImportHold;

    static constexpr std::size_t kWatchedFences = 16; // finite bound (§6)

    struct Slot {
        QualifiedBuffer buffer;
        BufferOwner owner{BufferOwner::decoder};
        LeaseState lease{LeaseState::unused};
        std::vector<std::pair<GraphicsContextId, std::uint64_t>> contexts; // latest submission per context
        std::uint64_t submissions{};
        std::optional<SyncFd> fence;
        Clock::time_point retire_started{};
        std::uint64_t token{};
        std::uint32_t consecutive_import_failures{};
    };
    struct Actions {
        std::vector<std::uint32_t> requeue;
        std::vector<int> close;
        std::vector<FrameIdentity> seen;
    };

    Slot* slot_for(std::uint32_t index, std::uint64_t token);
    void fault_locked(Refusal cause);
    void quarantine_locked(Slot& slot);
    void give_back_locked(Slot& slot);
    void flush_returns_locked(Actions& actions);
    void cancel_returns_locked();
    void poll_fences_locked();
    void poll_watched_locked(Actions& actions);
    void report_seen(const std::vector<FrameIdentity>& seen) const;
    void import_released();
    void note_outstanding_locked();
    void run(const Actions& actions);
    std::uint64_t retired_bytes_locked() const;

    void lease_mark_submitted(std::uint32_t index, std::uint64_t token, GraphicsContextId context);
    void lease_return_unused(std::uint32_t index, std::uint64_t token);
    void lease_retire_fence(std::uint32_t index, std::uint64_t token, SyncFd fence);
    void lease_retire_proofs(std::uint32_t index, std::uint64_t token, std::vector<ContextFinished> proofs);
    std::optional<ContextFinished> lease_finished(std::uint32_t index, std::uint64_t token,
                                                  const ContextFinishWitness& witness);
    void lease_dropped(std::uint32_t index, std::uint64_t token);
    void lease_import(std::uint32_t index, std::uint64_t token, bool ok);

    const CapturePoolConfig config_;
    Dependencies deps_;
    // Held by the decode owner's calls across their backend work, so a
    // shutdown never reclaims while a requeue is in flight. Taken before mutex_,
    // always with a bound: a stuck backend call never hangs another caller.
    std::timed_mutex backend_mutex_;
    const std::uint64_t serial_;
    mutable std::mutex mutex_;
    std::vector<Slot> slots_;
    std::optional<Refusal> fault_;
    std::optional<ResolvedColour> colour_;
    bool admitting_{true};
    bool reclaimed_{};
    std::uint64_t next_token_{1};
    PoolCounters counters_{};
    std::uint32_t import_holds_{};
    std::vector<std::pair<FrameIdentity, SyncFd>> watched_;
    std::vector<double> fence_waits_ms_;
    std::size_t fence_wait_next_{};
};

} // namespace aa::consumer::gpu
