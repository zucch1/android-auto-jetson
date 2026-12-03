// SPDX-License-Identifier: GPL-3.0-or-later
#include "ZeroCopyPresenter.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace aa::display::gpu_import {

namespace {

constexpr std::size_t kRememberedGenerations = 16;

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

std::uint64_t generation_of(const consumer::gpu::ZeroCopyPicture& picture) {
    return picture.slot ? picture.slot->frame().identity.capture_generation : 0;
}

consumer::gpu::ZeroCopyPicture without_slot(consumer::gpu::ZeroCopyPicture picture) {
    picture.slot.reset();
    return picture;
}

} // namespace

ZeroCopyPresenter::ZeroCopyPresenter(Observer observer, Wake wake)
    : observer_(std::move(observer)), wake_(std::move(wake)) {}

// A lease still held here has no cover: the lease's destructor quarantines it.
ZeroCopyPresenter::~ZeroCopyPresenter() = default;

void ZeroCopyPresenter::report(PresenterEvent::Stage stage, const consumer::gpu::ZeroCopyPicture& picture,
                             std::uint64_t drawn_ns, const char* reason) const {
    if (observer_) {
        observer_(PresenterEvent{stage, without_slot(picture), drawn_ns, now_ns(), reason});
    }
}

void ZeroCopyPresenter::count(std::uint64_t PresenterCounters::*counter) {
    const std::lock_guard lock{mutex_};
    ++(counters_.*counter);
}

bool ZeroCopyPresenter::detached_locked(std::uint64_t generation) const {
    return detaching_.count(generation) != 0
        || std::find(detached_.begin(), detached_.end(), generation) != detached_.end();
}

void ZeroCopyPresenter::publish(const consumer::gpu::ZeroCopyPicture& picture) {
    if (!picture.slot) {
        return;
    }
    std::optional<consumer::gpu::ZeroCopyPicture> displaced;
    PresenterEvent::Stage refused{};
    const char* reason = nullptr;
    bool accepted = false;
    {
        const std::lock_guard lock{mutex_};
        ++counters_.published;
        if (!visible_) {
            refused = PresenterEvent::Stage::hidden;
        } else if (detached_locked(generation_of(picture))) {
            refused = PresenterEvent::Stage::dropped;
            reason = "generation_detached";
        } else {
            displaced = std::exchange(pending_, picture);
            counters_.superseded += displaced ? 1U : 0U;
            if (!pending_since_) {
                pending_since_ = std::chrono::steady_clock::now();
            }
            accepted = true;
        }
    }
    if (displaced) {
        report(PresenterEvent::Stage::superseded, *displaced);
    }
    if (!accepted) {
        report(refused, picture, 0, reason);
    }
    // Dropped pictures return their unused lease with the last slot reference.
}

void ZeroCopyPresenter::detach(std::uint64_t capture_generation) {
    std::optional<consumer::gpu::ZeroCopyPicture> dropped;
    {
        const std::lock_guard lock{mutex_};
        if (!detached_locked(capture_generation)) {
            detaching_.insert(capture_generation);
        }
        if (pending_ && generation_of(*pending_) == capture_generation) {
            dropped = std::exchange(pending_, std::nullopt);
            pending_since_.reset();
        }
    }
    if (dropped) {
        report(PresenterEvent::Stage::dropped, *dropped, 0, "generation_detached");
    }
    if (wake_) {
        wake_();
    }
}

void ZeroCopyPresenter::clear() {
    std::optional<consumer::gpu::ZeroCopyPicture> dropped;
    {
        const std::lock_guard lock{mutex_};
        dropped = std::exchange(pending_, std::nullopt);
        pending_since_.reset();
        clear_requested_ = true;
    }
    if (dropped) {
        report(PresenterEvent::Stage::dropped, *dropped, 0, "stream_ended");
    }
    if (wake_) {
        wake_();
    }
}

void ZeroCopyPresenter::set_visible(bool visible) {
    std::optional<consumer::gpu::ZeroCopyPicture> dropped;
    {
        const std::lock_guard lock{mutex_};
        if (visible_ == visible) {
            return;
        }
        visible_ = visible;
        if (!visible) {
            dropped = std::exchange(pending_, std::nullopt);
            pending_since_.reset();
        }
    }
    if (dropped) {
        report(PresenterEvent::Stage::hidden, *dropped);
    }
    if (!visible && wake_) {
        wake_(); // a hidden presenter holds no lease
    }
}

bool ZeroCopyPresenter::render_stalled(std::chrono::steady_clock::time_point now,
                                       std::chrono::milliseconds limit) const {
    const std::lock_guard lock{mutex_};
    return visible_ && pending_since_ && now - *pending_since_ >= limit;
}

PresenterCounters ZeroCopyPresenter::counters() const {
    const std::lock_guard lock{mutex_};
    return counters_;
}

void ZeroCopyPresenter::retire_current(PresenterGl& gl, PresenterEvent::Stage stage, const char* reason) {
    if (!current_) {
        return;
    }
    if (!current_->queued && !current_->failed) {
        report(stage, current_->picture, current_->drawn_ns, reason);
    }
    if (current_->fence) {
        std::move(current_->lease).retire(std::move(*current_->fence));
    } else if (current_->proof) {
        std::move(current_->lease).retire(*current_->proof);
    } else if (const auto proof = current_->lease.finished(gl.finish())) {
        count(&PresenterCounters::finish_proofs);
        std::move(current_->lease).retire(*proof);
    } else {
        count(&PresenterCounters::quarantined); // the destructor quarantines it
    }
    current_.reset();
    awaiting_swap_ = false;
}

void ZeroCopyPresenter::destroy_imports(PresenterGl& gl, const std::set<std::uint64_t>& generations, bool all) {
    std::vector<Import> doomed;
    for (auto it = imports_.begin(); it != imports_.end();) {
        if (all || generations.count(it->first.capture_generation) != 0) {
            doomed.push_back(it->second);
            it = imports_.erase(it);
        } else {
            ++it;
        }
    }
    if (doomed.empty()) {
        return;
    }
    // §9 step 3: destroyed once safe, after the GPU is done with them.
    static_cast<void>(gl.finish());
    for (const Import& import : doomed) {
        gl.destroy(import);
        count(&PresenterCounters::images_destroyed);
    }
}

void ZeroCopyPresenter::process(PresenterGl& gl) {
    std::set<std::uint64_t> detaching;
    bool clear = false;
    bool hidden = false;
    {
        const std::lock_guard lock{mutex_};
        detaching = detaching_;
        clear = std::exchange(clear_requested_, false);
        hidden = !visible_;
    }
    if (current_ && !used_) {
        if (detaching.count(generation_of(current_->picture)) != 0) {
            retire_current(gl, PresenterEvent::Stage::dropped, "generation_detached");
        } else if (clear) {
            retire_current(gl, PresenterEvent::Stage::dropped, "stream_ended");
        } else if (hidden) {
            retire_current(gl, PresenterEvent::Stage::hidden, nullptr);
        }
    }
    if (detaching.empty()) {
        return;
    }
    if (current_ && detaching.count(generation_of(current_->picture)) != 0) {
        return; // in this pass: finish_pass() processes it
    }
    destroy_imports(gl, detaching, false);
    const std::lock_guard lock{mutex_};
    for (const std::uint64_t generation : detaching) {
        detaching_.erase(generation);
        detached_.push_back(generation);
    }
    while (detached_.size() > kRememberedGenerations) {
        detached_.pop_front();
    }
}

std::optional<Draw> ZeroCopyPresenter::prepare(PresenterGl& gl) {
    const auto context = gl.context();
    if (context == 0 || (context_ != 0 && context != context_)) {
        context_lost();
        if (context == 0) {
            return std::nullopt;
        }
    }
    context_ = context;
    process(gl);
    std::optional<consumer::gpu::ZeroCopyPicture> next;
    {
        const std::lock_guard lock{mutex_};
        next = std::exchange(pending_, std::nullopt);
        pending_since_.reset();
    }
    if (next) {
        // §5: the displayed lease is replaced; its latest cover retires it.
        retire_current(gl, PresenterEvent::Stage::superseded, nullptr);
        if (auto lease = next->slot->take()) {
            current_.emplace(Current{std::move(*lease), without_slot(*next), std::nullopt, std::nullopt, true, false,
                                     false, 0});
            current_->picture.slot = next->slot; // keeps the descriptor, not the lease
        } else {
            report(PresenterEvent::Stage::dropped, *next, 0, "lease_taken");
        }
    }
    if (!current_) {
        return std::nullopt;
    }
    // §4: submitted before any operation that can reference the allocation, and
    // a new use makes the earlier cover obsolete.
    current_->lease.mark_submitted(context);
    current_->fence.reset();
    current_->proof.reset();
    used_ = true;
    const consumer::gpu::GpuFrame frame = current_->lease.frame();
    const consumer::gpu::ImportCacheKey key{graphics_generation_, frame.identity.capture_generation,
                                            frame.planes[0].allocation_id};
    auto found = imports_.find(key);
    if (found != imports_.end() && current_->fresh && !gl.rebind(found->second)) {
        static_cast<void>(gl.finish());
        gl.destroy(found->second);
        count(&PresenterCounters::images_destroyed);
        imports_.erase(found);
        found = imports_.end();
    }
    if (found == imports_.end()) {
        const auto imported = gl.import(frame);
        current_->lease.report_import(imported.has_value());
        if (!imported) {
            // §4: a failed import is never cached; the next pass tries again.
            count(&PresenterCounters::import_failures);
            if (!current_->failed) {
                current_->failed = true;
                report(PresenterEvent::Stage::failed, current_->picture, 0, "import_failed");
            }
            return std::nullopt;
        }
        count(&PresenterCounters::images_created);
        found = imports_.emplace(key, *imported).first;
    } else if (current_->fresh) {
        current_->lease.report_import(true);
    }
    current_->fresh = false;
    return Draw{found->second, frame};
}

void ZeroCopyPresenter::drawn(bool ok) {
    if (!current_ || !used_) {
        return;
    }
    if (!ok) {
        if (!current_->failed && !current_->queued) {
            current_->failed = true;
            report(PresenterEvent::Stage::failed, current_->picture, 0, "draw_failed");
        }
        return;
    }
    if (current_->drawn_ns == 0) {
        current_->drawn_ns = now_ns();
    }
    awaiting_swap_ = !current_->queued;
}

void ZeroCopyPresenter::finish_pass(PresenterGl& gl) {
    if (!used_) {
        process(gl);
        return;
    }
    used_ = false;
    if (current_) {
        if (gl.context() != context_) {
            context_lost();
            return;
        }
        if (gl.native_fences()) {
            if (auto fence = gl.fence()) {
                current_->fence.emplace(std::move(*fence));
                count(&PresenterCounters::fences);
            }
            // Without it the lease stays submitted until a later cover.
        } else if (const auto proof = current_->lease.finished(gl.finish())) {
            current_->proof.emplace(*proof);
            count(&PresenterCounters::finish_proofs);
        }
    }
    process(gl);
}

void ZeroCopyPresenter::swapped() {
    if (!awaiting_swap_ || !current_ || current_->queued) {
        return;
    }
    awaiting_swap_ = false;
    current_->queued = true;
    count(&PresenterCounters::queued);
    report(PresenterEvent::Stage::queued, current_->picture, current_->drawn_ns);
}

void ZeroCopyPresenter::release(PresenterGl& gl) {
    std::optional<consumer::gpu::ZeroCopyPicture> dropped;
    {
        const std::lock_guard lock{mutex_};
        dropped = std::exchange(pending_, std::nullopt);
        pending_since_.reset();
        clear_requested_ = false;
    }
    if (dropped) {
        report(PresenterEvent::Stage::dropped, *dropped, 0, "scene_invalidated");
    }
    used_ = false;
    if (current_ && gl.context() == context_ && context_ != 0) {
        // §5: glFinish, then retire with ContextFinished.
        current_->fence.reset();
        current_->proof.reset();
        retire_current(gl, PresenterEvent::Stage::dropped, "scene_invalidated");
    } else if (current_) {
        context_lost();
    }
    destroy_imports(gl, {}, true);
    context_ = 0;
    ++graphics_generation_;
    const std::lock_guard lock{mutex_};
    for (const std::uint64_t generation : detaching_) {
        detached_.push_back(generation);
    }
    detaching_.clear();
}

void ZeroCopyPresenter::context_lost() {
    if (current_) {
        if (!current_->queued && !current_->failed) {
            report(PresenterEvent::Stage::failed, current_->picture, current_->drawn_ns, "context_lost");
        }
        // A cover taken before the loss still holds; without one the lease's
        // destructor quarantines it and faults its generation.
        if (current_->fence) {
            std::move(current_->lease).retire(std::move(*current_->fence));
        } else if (current_->proof) {
            std::move(current_->lease).retire(*current_->proof);
        } else {
            count(&PresenterCounters::quarantined);
        }
        current_.reset();
    }
    imports_.clear(); // gone with the context
    context_ = 0;
    used_ = false;
    awaiting_swap_ = false;
    ++graphics_generation_;
}

} // namespace aa::display::gpu_import
