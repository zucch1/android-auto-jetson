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

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>

namespace aa::display::gpu_import {

// An imported allocation: an EGLImage and the external texture bound to it.
struct Import final {
    std::uintptr_t image{};
    std::uint32_t texture{};
};

// The GL side. Called on the render thread only, with its context current.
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
    virtual void destroy(const Import& import) = 0;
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
    // or of a detached generation: not accepted.
    void publish(const consumer::gpu::ZeroCopyPicture& picture);
    // §9 step 2: no new use of this generation; what was submitted is retired
    // and its imports destroyed on the next render-thread call.
    void detach(std::uint64_t capture_generation);
    void clear(); // the stream ended: drop the pending and displayed picture
    void set_visible(bool visible);
    // A visible pending picture no render pass has taken for `limit`.
    [[nodiscard]] bool render_stalled(std::chrono::steady_clock::time_point now,
                                      std::chrono::milliseconds limit = std::chrono::milliseconds{500}) const;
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
    // A context lost or absent: no proof; unfenced submitted leases quarantine.
    void context_lost();

private:
    struct Current {
        consumer::gpu::FrameLease lease;
        consumer::gpu::ZeroCopyPicture picture;
        std::optional<consumer::gpu::SyncFd> fence;
        std::optional<consumer::gpu::ContextFinished> proof;
        bool fresh{true}; // promoted since its last bind
        bool queued{};
        bool failed{}; // a failed disposition was reported
        std::uint64_t drawn_ns{};
    };

    void report(PresenterEvent::Stage stage, const consumer::gpu::ZeroCopyPicture& picture, std::uint64_t drawn_ns = 0,
              const char* reason = nullptr) const;
    void retire_current(PresenterGl& gl, PresenterEvent::Stage stage, const char* reason);
    void destroy_imports(PresenterGl& gl, const std::set<std::uint64_t>& generations, bool all);
    [[nodiscard]] bool detached_locked(std::uint64_t generation) const;
    void count(std::uint64_t PresenterCounters::*counter);

    const Observer observer_;
    const Wake wake_;

    mutable std::mutex mutex_;
    std::optional<consumer::gpu::ZeroCopyPicture> pending_;
    std::optional<std::chrono::steady_clock::time_point> pending_since_;
    bool visible_{true};
    bool clear_requested_{};
    std::set<std::uint64_t> detaching_;     // detached, not yet processed
    std::deque<std::uint64_t> detached_;    // recently processed generations
    PresenterCounters counters_{};

    // Render thread only.
    std::optional<Current> current_;
    std::unordered_map<consumer::gpu::ImportCacheKey, Import, consumer::gpu::ImportCacheKeyHash> imports_;
    consumer::gpu::GraphicsContextId context_{};
    std::uint64_t graphics_generation_{1};
    bool used_{};         // the current lease was used in this pass
    bool awaiting_swap_{};
};

} // namespace aa::display::gpu_import
