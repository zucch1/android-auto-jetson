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

void ZeroCopyPresenter::report(PresenterEvent::Stage stage, const Published& published, std::uint64_t drawn_ns,
                               const char* reason, const Published* by, std::uint64_t observed_ns) const {
    if (!observer_) {
        return;
    }
    // Nothing uses the time or the replacement of a superseded picture without
    // a token (pacing off): no clock read, nothing filled in.
    const bool unpaced = stage == PresenterEvent::Stage::superseded && published.publication == 0;
    if (observed_ns == 0 && !unpaced) {
        observed_ns = now_ns();
    }
    PresenterEvent event{stage, without_slot(published.picture), drawn_ns, observed_ns, reason, published.publication};
    if (by != nullptr && !unpaced) {
        event.by_frame = by->picture.frame;
        event.by_timestamp_ns = by->picture.timestamp_ns;
        event.by_publication = by->publication;
    }
    observer_(event);
}

void ZeroCopyPresenter::count(std::uint64_t PresenterCounters::*counter) {
    const std::lock_guard lock{mutex_};
    ++(counters_.*counter);
}

bool ZeroCopyPresenter::detached_locked(std::uint64_t generation) const {
    return detaching_.count(generation) != 0
        || std::find(detached_.begin(), detached_.end(), generation) != detached_.end();
}

std::uint64_t ZeroCopyPresenter::publish(const consumer::gpu::ZeroCopyPicture& picture) {
    if (!picture.slot) {
        return 0;
    }
    std::optional<Published> displaced;
    Published offered{picture};
    std::uint64_t replaced_ns = 0;
    PresenterEvent::Stage refused{};
    const char* reason = nullptr;
    bool accepted = false;
    const bool paced = pacing_.load(std::memory_order_relaxed);
    {
        const std::lock_guard lock{mutex_};
        ++counters_.published;
        offered.publication = paced ? ++publications_ : 0;
        if (!visible_) {
            refused = PresenterEvent::Stage::hidden;
        } else if (detached_locked(generation_of(picture))) {
            refused = PresenterEvent::Stage::dropped;
            reason = "generation_detached";
        } else {
            displaced = std::exchange(pending_, offered);
            counters_.superseded += displaced ? 1U : 0U;
            if (displaced && paced) {
                replaced_ns = now_ns(); // §12 (#290): timed at the exchange
            }
            if (!pending_since_) {
                pending_since_ = std::chrono::steady_clock::now();
            }
            accepted = true;
        }
    }
    if (displaced) {
        report(PresenterEvent::Stage::superseded, *displaced, 0, nullptr, &offered, replaced_ns);
    }
    if (!accepted) {
        report(refused, offered, 0, reason);
    }
    // Dropped pictures return their unused lease with the last slot reference.
    return offered.publication;
}

void ZeroCopyPresenter::detach(std::uint64_t capture_generation) {
    std::optional<Published> dropped;
    {
        const std::lock_guard lock{mutex_};
        if (!detached_locked(capture_generation)) {
            detaching_.insert(capture_generation);
        }
        if (pending_ && generation_of(pending_->picture) == capture_generation) {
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
    std::optional<Published> dropped;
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
    std::optional<Published> dropped;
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

bool ZeroCopyPresenter::picture_pending() const {
    const std::lock_guard lock{mutex_};
    return pending_.has_value();
}

bool ZeroCopyPresenter::release_pending() const {
    const std::lock_guard lock{mutex_};
    // A hidden presenter keeps its imports; only the lease must go.
    return !detaching_.empty() ? holding_ : (clear_requested_ || !visible_) && displaying_;
}

void ZeroCopyPresenter::note_holding() {
    const bool displaying = current_.has_value();
    const bool holding = displaying || !imports_.empty() || !orphaned_.empty();
    const std::lock_guard lock{mutex_};
    displaying_ = displaying;
    holding_ = holding;
}

PresenterCounters ZeroCopyPresenter::counters() const {
    const std::lock_guard lock{mutex_};
    return counters_;
}

void ZeroCopyPresenter::retire_current(PresenterGl& gl, PresenterEvent::Stage stage, const char* reason,
                                       const Published* by) {
    if (!current_) {
        return;
    }
    if (!current_->queued) {
        // §16 gate 7: one terminal record per picture.
        const bool failed = current_->failure != nullptr;
        report(failed ? PresenterEvent::Stage::failed : stage, current_->shown, current_->drawn_ns,
               failed ? current_->failure : reason, failed ? nullptr : by);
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

bool ZeroCopyPresenter::destroy_imports(PresenterGl& gl, const std::set<std::uint64_t>& generations, bool all) {
    const auto doomed = [&](const auto& entry) { return all || generations.count(entry.first.capture_generation) != 0; };
    if (std::any_of(imports_.begin(), imports_.end(), doomed)) {
        // §9 step 3: destroyed once safe, after the GPU is done with them.
        if (!consumer::gpu::ContextFinished::witness_valid(gl.finish())) {
            return false;
        }
        for (auto it = imports_.begin(); it != imports_.end();) {
            if (doomed(*it)) {
                orphaned_.emplace_back(it->first.capture_generation, it->second);
                it = imports_.erase(it);
            } else {
                ++it;
            }
        }
    }
    settle(gl);
    return true;
}

void ZeroCopyPresenter::orphan_imports() {
    for (const auto& [key, import] : imports_) {
        orphaned_.emplace_back(key.capture_generation, import);
    }
    imports_.clear();
}

void ZeroCopyPresenter::settle(PresenterGl& gl) {
    for (auto it = orphaned_.begin(); it != orphaned_.end();) {
        Import& import = it->second;
        if (import.image != 0 && gl.destroy_image(import)) {
            import.image = 0;
        }
        if (import.texture != 0) {
            if (gl.owns(import)) {
                gl.delete_texture(import);
                import.texture = 0;
            } else if (!gl.share_group_alive(import)) {
                import.texture = 0; // gone with its share group
            }
        }
        if (import.image == 0 && import.texture == 0) {
            count(&PresenterCounters::images_destroyed);
            it = orphaned_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = holds_.begin(); it != holds_.end();) {
        const std::uint64_t generation = it->first;
        const bool imported =
            std::any_of(imports_.begin(), imports_.end(),
                        [generation](const auto& entry) { return entry.first.capture_generation == generation; })
            || std::any_of(orphaned_.begin(), orphaned_.end(),
                           [generation](const auto& entry) { return entry.first == generation; });
        if (imported) {
            ++it;
        } else {
            std::move(it->second).release();
            it = holds_.erase(it);
        }
    }
}

void ZeroCopyPresenter::process(PresenterGl& gl) {
    const Mirror mirror{*this};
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
        if (detaching.count(generation_of(current_->shown.picture)) != 0) {
            retire_current(gl, PresenterEvent::Stage::dropped, "generation_detached");
        } else if (clear) {
            retire_current(gl, PresenterEvent::Stage::dropped, "stream_ended");
        } else if (hidden) {
            retire_current(gl, PresenterEvent::Stage::hidden, nullptr);
        }
    }
    if (detaching.empty()) {
        settle(gl);
        return;
    }
    if (current_ && detaching.count(generation_of(current_->shown.picture)) != 0) {
        return; // in this pass: finish_pass() processes it
    }
    if (!destroy_imports(gl, detaching, false)) {
        return; // tried again; meanwhile the pool waits
    }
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
    const Mirror mirror{*this};
    const auto context = gl.context();
    if (context == 0 || (context_ != 0 && context != context_)) {
        context_lost(gl);
        if (context == 0) {
            return std::nullopt;
        }
    }
    context_ = context;
    process(gl);
    std::optional<Published> next;
    {
        const std::lock_guard lock{mutex_};
        next = std::exchange(pending_, std::nullopt);
        pending_since_.reset();
    }
    if (next) {
        // §5: the displayed lease is replaced; its latest cover retires it.
        retire_current(gl, PresenterEvent::Stage::superseded, nullptr, &*next);
        if (auto lease = next->picture.slot->take()) {
            // The kept picture's slot keeps the descriptor, not the lease.
            current_.emplace(Current{std::move(*lease), std::move(*next), std::nullopt, std::nullopt});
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
    drew_ = false;
    const consumer::gpu::GpuFrame frame = current_->lease.frame();
    const consumer::gpu::ImportCacheKey key{graphics_generation_, frame.identity.capture_generation,
                                            frame.planes[0].allocation_id};
    auto found = imports_.find(key);
    if (found != imports_.end() && current_->fresh && !gl.rebind(found->second)) {
        if (!consumer::gpu::ContextFinished::witness_valid(gl.finish())) {
            return std::nullopt;
        }
        orphaned_.emplace_back(key.capture_generation, found->second);
        imports_.erase(found);
        found = imports_.end();
        settle(gl);
    }
    if (found == imports_.end()) {
        const auto imported = gl.import(frame);
        current_->lease.report_import(imported.has_value());
        if (!imported) {
            // §4: a failed import is never cached; the next pass tries again.
            count(&PresenterCounters::import_failures);
            current_->failure = "import_failed";
            return std::nullopt;
        }
        count(&PresenterCounters::images_created);
        found = imports_.emplace(key, *imported).first;
        if (holds_.count(key.capture_generation) == 0) {
            if (auto hold = current_->lease.hold_import()) {
                holds_.emplace(key.capture_generation, std::move(*hold));
            }
        }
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
        current_->failure = "draw_failed";
        return;
    }
    current_->failure = nullptr;
    if (current_->drawn_ns == 0) {
        current_->drawn_ns = now_ns();
    }
    drew_ = true;
    awaiting_swap_ = !current_->queued;
}

void ZeroCopyPresenter::finish_pass(PresenterGl& gl) {
    const Mirror mirror{*this};
    if (!used_) {
        process(gl);
        return;
    }
    used_ = false;
    if (current_) {
        if (gl.context() != context_) {
            context_lost(gl);
            return;
        }
        // §11: the completion of the first pass that drew the picture. Without
        // a cover for that pass there is no observation: a redraw is never
        // reported in its place.
        const bool observe = drew_ && !current_->watched;
        current_->watched = current_->watched || drew_;
        if (gl.native_fences()) {
            if (auto fence = gl.fence()) {
                if (observe) {
                    current_->lease.watch_fence(*fence);
                }
                current_->fence.emplace(std::move(*fence));
                count(&PresenterCounters::fences);
            }
            // Without it the lease stays submitted until a later cover.
        } else if (const auto proof = current_->lease.finished(gl.finish())) {
            if (observe) {
                current_->lease.report_covered();
            }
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
    report(PresenterEvent::Stage::queued, current_->shown, current_->drawn_ns);
}

void ZeroCopyPresenter::release(PresenterGl& gl) {
    const Mirror mirror{*this};
    std::optional<Published> dropped;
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
        context_lost(gl);
    }
    if (!destroy_imports(gl, {}, true)) {
        // No proof, and no later chance to take one here: the images are
        // destroyed and their pool holds released now. An uncovered current
        // lease was quarantined above, and the retirement fences of earlier
        // leases still hold back reclaim. A texture this context cannot delete
        // keeps its hold; so does an image eglDestroyImageKHR fails on: settle()
        // keeps both, and tries again on the next render-thread call.
        orphan_imports();
        settle(gl);
    }
    context_ = 0;
    ++graphics_generation_;
    const std::lock_guard lock{mutex_};
    for (const std::uint64_t generation : detaching_) {
        detached_.push_back(generation);
    }
    detaching_.clear();
}

void ZeroCopyPresenter::context_lost(PresenterGl& gl) {
    const Mirror mirror{*this};
    if (current_) {
        if (!current_->queued) {
            report(PresenterEvent::Stage::failed, current_->shown, current_->drawn_ns,
                   current_->failure != nullptr ? current_->failure : "context_lost");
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
    orphan_imports();
    settle(gl);
    context_ = 0;
    used_ = false;
    awaiting_swap_ = false;
    ++graphics_generation_;
}

} // namespace aa::display::gpu_import
