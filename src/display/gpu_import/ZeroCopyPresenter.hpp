// SPDX-License-Identifier: GPL-3.0-or-later
// The presenter's ownership rules for route A (docs/gpu-video.md §4, §5, §9),
// free of Qt and EGL: the newest published picture is promoted at a render
// pass, its lease is marked submitted before any GPU use, every pass that used
// it ends in one fence (or a glFinish proof), and it is retired only with that
// cover. Imports are cached per allocation and generation, and destroyed once
// their generation is retired. The Qt adapter supplies the GL side.
#pragma once

#include <aa/consumer/gpu/FrameLease.hpp>
#include <aa/consumer/gpu/ZeroCopyPicture.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace aa::display::gpu_import {

// An imported allocation: an EGLImage and the external texture bound to it,
// with the EGLDisplay that owns the image and the context share group that
// owns the texture name.
struct Import final {
    std::uintptr_t image{};
    std::uint32_t texture{};
    std::uintptr_t display{};
    std::uint64_t share_group{};
};

// The GL side. Called on the render thread only, with its context current
// except where noted.
class PresenterGl {
public:
    PresenterGl() = default;
    PresenterGl(const PresenterGl&) = delete;
    PresenterGl& operator=(const PresenterGl&) = delete;
    virtual ~PresenterGl() = default;
    // The current context (0: none, or not usable).
    [[nodiscard]] virtual consumer::gpu::GraphicsContextId context() = 0;
    [[nodiscard]] virtual std::optional<Import> import(const consumer::gpu::GpuFrame& frame) = 0;
    // Binds a cached import to its texture again before sampling a new picture
    // of the same allocation.
    [[nodiscard]] virtual bool rebind(const Import& import) = 0;
    // §4 "Fence creation": whether native fences exist, and one after the
    // final commands (nothing if it could not be created or duplicated).
    [[nodiscard]] virtual bool native_fences() = 0;
    [[nodiscard]] virtual std::optional<consumer::gpu::SyncFd> fence() = 0;
    // glFinish and what it observed.
    [[nodiscard]] virtual consumer::gpu::ContextFinishWitness finish() = 0;
    // Whether the current context owns the import's texture name or shares
    // with its owner: only then may it be deleted.
    [[nodiscard]] virtual bool owns(const Import& import) = 0;
    // Whether the import's share group still exists (needs no current
    // context). A gone group took its texture names with it.
    [[nodiscard]] virtual bool share_group_alive(const Import& import) = 0;
    virtual void delete_texture(const Import& import) = 0;
    // eglDestroyImage on the import's own display (needs no current context).
    [[nodiscard]] virtual bool destroy_image(const Import& import) = 0;
};

struct PresenterEvent final {
    // `queued`: drawn and the swap queued (§11); the others are the
    // dispositions of a picture that is never queued.
    enum class Stage : std::uint8_t { queued, superseded, hidden, dropped, failed };
    Stage stage{};
    consumer::gpu::ZeroCopyPicture picture{}; // without its slot
    std::uint64_t drawn_ns{};
    std::uint64_t observed_ns{};
    const char* reason{};
    // The picture's publish() token (0: published with pacing off).
    // `superseded` with a token also names the picture that replaced it, and
    // observed_ns is when it did (§12 pacing records); without one, observed_ns
    // and the by_ fields are 0.
    std::uint64_t publication{};
    std::uint64_t by_frame{};
    std::uint64_t by_timestamp_ns{};
    std::uint64_t by_publication{};
};

struct PresenterCounters final {
    std::uint64_t published{};
    std::uint64_t superseded{};
    std::uint64_t queued{};
    std::uint64_t fences{};
    std::uint64_t finish_proofs{};
    std::uint64_t images_created{};
    std::uint64_t images_destroyed{};
    std::uint64_t import_failures{};
    std::uint64_t quarantined{}; // submitted leases given up without cover
};

struct Draw final {
    Import import{};
    consumer::gpu::GpuFrame frame{};
};

class ZeroCopyPresenter final {
public:
    using Observer = std::function<void(const PresenterEvent&)>; // any thread; must not block
    // Asks the render thread to call process() soon (any thread).
    using Wake = std::function<void()>;
    ZeroCopyPresenter(Observer observer, Wake wake);
    ~ZeroCopyPresenter();
    ZeroCopyPresenter(const ZeroCopyPresenter&) = delete;
    ZeroCopyPresenter& operator=(const ZeroCopyPresenter&) = delete;

    // ---- Any thread ----
    // Latest wins: a pending picture replaced here goes back unused. Hidden,
    // or of a detached generation: not accepted. With pacing on, returns the
    // publication token its events carry, accepted or not; 0 with pacing off,
    // or without a slot (no events at all).
    std::uint64_t publish(const consumer::gpu::ZeroCopyPicture& picture);
    // #290: whether publications carry pacing tokens and replacement times (a
    // pacing log is set). Off by default.
    void set_pacing(bool on) noexcept { pacing_.store(on, std::memory_order_relaxed); }
    // §9 step 2: no new use of this generation; what was submitted is retired
    // and its imports destroyed on the next render-thread call.
    void detach(std::uint64_t capture_generation);
    void clear(); // the stream ended: drop the pending and displayed picture
    void set_visible(bool visible);
    // A visible pending picture no render pass has taken for `limit`.
    [[nodiscard]] bool render_stalled(std::chrono::steady_clock::time_point now,
                                      std::chrono::milliseconds limit = std::chrono::milliseconds{500}) const;
    [[nodiscard]] bool picture_pending() const; // published, and no pass has taken it
    // Whether the render thread still owes a release: a detach, a clear or a
    // hidden presenter with a lease or imports.
    [[nodiscard]] bool release_pending() const;
    [[nodiscard]] PresenterCounters counters() const;

    // ---- Render thread ----
    // Detaches, clears and hiding, without drawing.
    void process(PresenterGl& gl);
    // Promotes the newest pending picture and marks the displayed lease
    // submitted. Returns what to sample, or nothing.
    [[nodiscard]] std::optional<Draw> prepare(PresenterGl& gl);
    void drawn(bool ok); // the draw of prepare()'s picture succeeded or not
    // After the pass that used a lease: one fence (or finish proof) covering it.
    void finish_pass(PresenterGl& gl);
    void swapped();
    // A live context going away (§5 "Context loss"): finish, retire, destroy.
    void release(PresenterGl& gl);
    // A context lost, replaced or absent: no proof; unfenced submitted leases
    // quarantine. Images go on their own display; texture names only on their
    // share group, now or once it is current or gone.
    void context_lost(PresenterGl& gl);

private:
    // A picture and the publication that brought it.
    struct Published {
        consumer::gpu::ZeroCopyPicture picture;
        std::uint64_t publication{};
    };
    struct Current {
        consumer::gpu::FrameLease lease;
        Published shown;
        std::optional<consumer::gpu::SyncFd> fence;
        std::optional<consumer::gpu::ContextFinished> proof;
        bool fresh{true}; // promoted since its last bind
        bool queued{};
        // A failed import or draw that a later pass may still make good: it is
        // the picture's disposition only if it retires without a swap.
        const char* failure{};
        bool watched{}; // its first drawing pass has ended: no later one is observed
        std::uint64_t drawn_ns{};
    };

    // `by`: the replacement of a superseded picture. observed_ns 0: now.
    void report(PresenterEvent::Stage stage, const Published& published, std::uint64_t drawn_ns = 0,
                const char* reason = nullptr, const Published* by = nullptr, std::uint64_t observed_ns = 0) const;
    void retire_current(PresenterGl& gl, PresenterEvent::Stage stage, const char* reason,
                        const Published* by = nullptr);
    // False when the GPU could not be proved idle: nothing was destroyed.
    [[nodiscard]] bool destroy_imports(PresenterGl& gl, const std::set<std::uint64_t>& generations, bool all);
    void orphan_imports();
    // Destroys what can be destroyed of the orphaned imports, then releases
    // the pool hold of every generation with no import left.
    void settle(PresenterGl& gl);
    [[nodiscard]] bool detached_locked(std::uint64_t generation) const;
    void count(std::uint64_t PresenterCounters::*counter);
    void note_holding(); // render thread: mirrors current_ and the imports
    // Runs note_holding() on leaving a render-thread call.
    struct Mirror {
        ZeroCopyPresenter& presenter;
        explicit Mirror(ZeroCopyPresenter& owner) : presenter(owner) {}
        ~Mirror() { presenter.note_holding(); }
        Mirror(const Mirror&) = delete;
        Mirror& operator=(const Mirror&) = delete;
    };

    const Observer observer_;
    const Wake wake_;

    mutable std::mutex mutex_;
    std::optional<Published> pending_;
    std::uint64_t publications_{};
    std::atomic<bool> pacing_{};
    std::optional<std::chrono::steady_clock::time_point> pending_since_;
    bool visible_{true};
    bool clear_requested_{};
    std::set<std::uint64_t> detaching_;     // detached, not yet processed
    std::deque<std::uint64_t> detached_;    // recently processed generations
    bool holding_{};                        // a lease or an import is alive
    bool displaying_{};                     // a lease is displayed
    PresenterCounters counters_{};

    // Render thread only.
    std::optional<Current> current_;
    std::unordered_map<consumer::gpu::ImportCacheKey, Import, consumer::gpu::ImportCacheKeyHash> imports_;
    std::vector<std::pair<std::uint64_t, Import>> orphaned_; // by capture generation
    // One per generation with an import: the pool waits for its release. Left
    // unreleased (this presenter gone with imports alive) it holds for good.
    std::map<std::uint64_t, consumer::gpu::ImportHold> holds_;
    consumer::gpu::GraphicsContextId context_{};
    std::uint64_t graphics_generation_{1};
    bool used_{};         // the current lease was used in this pass
    bool drew_{};         // and drawn successfully in it
    bool awaiting_swap_{};
};

} // namespace aa::display::gpu_import
