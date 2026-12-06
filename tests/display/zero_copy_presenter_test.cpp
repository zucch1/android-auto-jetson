// SPDX-License-Identifier: GPL-3.0-or-later
// The route A presenter's ownership rules (docs/gpu-video.md §4, §5, §9, §16
// gate 3) with a fake GL side and a real CapturePool.
#include "../consumer/gpu/GpuFakes.hpp"

#include "ZeroCopyPresenter.hpp"

#include <gtest/gtest.h>

#include <map>
#include <set>

namespace aa::display::gpu_import {
namespace {

namespace gpu = consumer::gpu;
namespace test = consumer::gpu::test;
using Stage = PresenterEvent::Stage;

class FakeGl final : public PresenterGl {
public:
    gpu::GraphicsContextId context() override { return current; }
    std::optional<Import> import(const gpu::GpuFrame& frame) override {
        if (fail_imports > 0) {
            --fail_imports;
            return std::nullopt;
        }
        ++imports;
        imported_allocations.push_back(frame.planes[0].allocation_id);
        ++next_image;
        return Import{next_image, static_cast<std::uint32_t>(next_image), 1, group_of(current)};
    }
    bool rebind(const Import&) override {
        ++rebinds;
        return true;
    }
    bool native_fences() override { return native; }
    std::optional<gpu::SyncFd> fence() override {
        if (fail_fence) {
            return std::nullopt;
        }
        const int fd = test::make_fd();
        fences->set(fd, signal ? gpu::FenceStatus::signalled : gpu::FenceStatus::pending);
        last_fence = fd;
        return gpu::SyncFd::adopt(fd);
    }
    gpu::ContextFinishWitness finish() override {
        ++finishes;
        return gpu::ContextFinishWitness{current, live, live, live, false};
    }
    bool owns(const Import& import) override { return current != 0 && group_of(current) == import.share_group; }
    bool share_group_alive(const Import& import) override { return dead_groups.count(import.share_group) == 0; }
    void delete_texture(const Import& import) override {
        EXPECT_TRUE(owns(import)) << "a texture name deleted outside its share group";
        ++textures_deleted;
    }
    bool destroy_image(const Import& import) override {
        EXPECT_EQ(import.display, 1U);
        ++destroyed;
        return true;
    }
    // A context is its own share group unless listed.
    std::uint64_t group_of(gpu::GraphicsContextId context) const {
        const auto found = groups.find(context);
        return found == groups.end() ? context : found->second;
    }

    std::shared_ptr<test::FakeFences> fences;
    gpu::GraphicsContextId current{5};
    bool native{true};
    bool signal{true};
    bool fail_fence{};
    bool live{true};
    unsigned fail_imports{};
    unsigned imports{};
    unsigned rebinds{};
    unsigned finishes{};
    unsigned destroyed{}; // EGLImages
    unsigned textures_deleted{};
    std::map<gpu::GraphicsContextId, std::uint64_t> groups;
    std::set<std::uint64_t> dead_groups;
    std::uintptr_t next_image{};
    int last_fence{-1};
    std::vector<std::uint64_t> imported_allocations;
};

struct Fixture {
    std::shared_ptr<test::FakeBackend> backend = std::make_shared<test::FakeBackend>();
    std::shared_ptr<test::FakeFences> fences = std::make_shared<test::FakeFences>();
    std::shared_ptr<gpu::CapturePool> pool;
    std::vector<PresenterEvent> events;
    std::vector<std::uint64_t> seen; // frames whose drawing pass was observed complete
    unsigned wakes{};
    FakeGl gl;
    std::unique_ptr<ZeroCopyPresenter> presenter = std::make_unique<ZeroCopyPresenter>(
        [this](const PresenterEvent& event) { events.push_back(event); }, [this] { ++wakes; });

    Fixture() {
        gl.fences = fences;
        auto entry = test::test_entry();
        entry.progress_reserve = 0;
        auto check = gpu::check_pool(*gpu::derive_layout(entry, 1920, 1088), test::test_pool(6));
        gpu::CapturePool::Dependencies dependencies;
        dependencies.backend = backend;
        dependencies.fences = fences;
        dependencies.fence_seen = [this](const gpu::FrameIdentity& identity, gpu::Clock::time_point) {
            seen.push_back(identity.frame);
        };
        pool = gpu::CapturePool::create(gpu::CapturePoolConfig{1, 9}, check.buffers, std::move(dependencies));
    }
    gpu::ZeroCopyPicture picture(std::uint32_t index, std::uint64_t frame) {
        auto acquired = pool->acquire(gpu::FrameIdentity{1, 9, index, frame, frame, frame}, gpu::ResolvedColour{});
        gpu::ZeroCopyPicture picture;
        picture.frame = frame;
        picture.capture_generation = 9;
        picture.slot = std::make_shared<gpu::PictureSlot>(std::move(std::get<gpu::FrameLease>(acquired)));
        return picture;
    }
    // One render pass that draws what the presenter gives and queues a swap.
    bool pass(bool draw_ok = true) {
        const auto draw = presenter->prepare(gl);
        if (draw) {
            presenter->drawn(draw_ok);
        }
        presenter->finish_pass(gl);
        presenter->swapped();
        return draw.has_value();
    }
    std::size_t requeues(std::uint32_t index) {
        pool->poll();
        return backend->requeues_of(index);
    }
    gpu::CapturePool::Teardown shutdown() {
        return pool->shutdown(gpu::Clock::now() + std::chrono::seconds{10});
    }
    std::vector<Stage> stages() const {
        std::vector<Stage> result;
        for (const auto& event : events) {
            result.push_back(event.stage);
        }
        return result;
    }
};

TEST(ZeroCopyPresenter, ReplacedPicturesRetireWithTheirLatestFenceAndImportsAreReused) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    ASSERT_TRUE(f.pass()); // a redraw with no new picture
    EXPECT_EQ(f.requeues(0), 0U);
    f.presenter->publish(f.picture(1, 2));
    ASSERT_TRUE(f.pass());
    EXPECT_EQ(f.requeues(0), 1U); // its fence signalled
    EXPECT_EQ(f.gl.imports, 2U);
    f.presenter->publish(f.picture(0, 3)); // the same allocation again
    ASSERT_TRUE(f.pass());
    EXPECT_EQ(f.gl.imports, 2U);
    EXPECT_EQ(f.gl.rebinds, 1U);
    EXPECT_EQ(f.gl.finishes, 0U);
    EXPECT_EQ(f.stages(), (std::vector<Stage>{Stage::queued, Stage::queued, Stage::queued}));
    EXPECT_EQ(f.presenter->counters().fences, 4U);
    EXPECT_FALSE(f.pool->fault());
}

TEST(ZeroCopyPresenter, ALatestPublicationWinsAndTheReplacedOneGoesBackUnused) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    f.presenter->publish(f.picture(1, 2));
    EXPECT_EQ(f.requeues(0), 1U);
    ASSERT_TRUE(f.pass());
    EXPECT_EQ(f.stages(), (std::vector<Stage>{Stage::superseded, Stage::queued}));
    EXPECT_EQ(f.presenter->counters().superseded, 1U);
}

// #290: without a pacing log no token is handed out.
TEST(ZeroCopyPresenter, WithPacingOffPublicationsCarryNoToken) {
    Fixture f;
    const auto publish = [&](std::uint32_t index, std::uint64_t frame) {
        auto picture = f.picture(index, frame);
        picture.timestamp_ns = frame * 1000;
        return f.presenter->publish(picture);
    };
    EXPECT_EQ(publish(0, 1), 0U);
    EXPECT_EQ(publish(1, 2), 0U); // replaces the first in the mailbox
    // Drawn, but the next one is promoted before its swap.
    ASSERT_TRUE(f.presenter->prepare(f.gl));
    f.presenter->drawn(true);
    f.presenter->finish_pass(f.gl);
    EXPECT_EQ(publish(2, 3), 0U);
    ASSERT_TRUE(f.pass());
    ASSERT_EQ(f.stages(), (std::vector<Stage>{Stage::superseded, Stage::superseded, Stage::queued}));
    for (const auto& event : f.events) {
        EXPECT_EQ(event.publication, 0U);
        EXPECT_EQ(event.by_frame, 0U);
        EXPECT_EQ(event.by_timestamp_ns, 0U);
        EXPECT_EQ(event.by_publication, 0U);
    }
    // Neither replaced picture was timed; the queued one still is.
    EXPECT_EQ(f.events[0].observed_ns, 0U);
    EXPECT_EQ(f.events[1].observed_ns, 0U);
    EXPECT_NE(f.events[2].observed_ns, 0U);
    // Turned on, the next publication gets the first token.
    f.presenter->set_pacing(true);
    EXPECT_EQ(publish(0, 4), 1U);
}

// §12: the pacing records are built from these.
TEST(ZeroCopyPresenter, EveryPublicationHasATokenAndItsReplacementIsNamedWithTheTime) {
    Fixture f;
    f.presenter->set_pacing(true);
    const auto publish = [&](std::uint32_t index, std::uint64_t frame) {
        auto picture = f.picture(index, frame);
        picture.timestamp_ns = frame * 1000;
        return f.presenter->publish(picture);
    };
    const auto now = [] {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    };
    const auto first = publish(0, 1);
    const auto before = now();
    const auto second = publish(1, 2); // replaced in the mailbox
    const auto after = now();
    EXPECT_NE(first, 0U);
    EXPECT_GT(second, first);
    ASSERT_EQ(f.events.size(), 1U);
    EXPECT_EQ(f.events[0].stage, Stage::superseded);
    EXPECT_EQ(f.events[0].publication, first);
    EXPECT_EQ(f.events[0].by_publication, second);
    EXPECT_EQ(f.events[0].by_frame, 2U);
    EXPECT_EQ(f.events[0].by_timestamp_ns, 2000U);
    EXPECT_GE(f.events[0].observed_ns, before);
    EXPECT_LE(f.events[0].observed_ns, after);
    // Drawn, but the next one is promoted before its swap.
    ASSERT_TRUE(f.presenter->prepare(f.gl));
    f.presenter->drawn(true);
    f.presenter->finish_pass(f.gl);
    const auto third = publish(2, 3);
    ASSERT_TRUE(f.pass());
    ASSERT_EQ(f.events.size(), 3U);
    EXPECT_EQ(f.events[1].stage, Stage::superseded);
    EXPECT_EQ(f.events[1].publication, second);
    EXPECT_EQ(f.events[1].by_publication, third);
    EXPECT_EQ(f.events[2].stage, Stage::queued);
    EXPECT_EQ(f.events[2].publication, third);
    // Refused and dropped publications are settled under their own tokens.
    const auto fourth = publish(3, 4);
    f.presenter->set_visible(false);
    const auto fifth = publish(4, 5);
    ASSERT_EQ(f.events.size(), 5U);
    EXPECT_EQ(f.events[3].stage, Stage::hidden);
    EXPECT_EQ(f.events[3].publication, fourth);
    EXPECT_EQ(f.events[4].stage, Stage::hidden);
    EXPECT_EQ(f.events[4].publication, fifth);
    EXPECT_EQ(f.events[4].by_publication, 0U);
    EXPECT_EQ(f.presenter->publish(gpu::ZeroCopyPicture{}), 0U); // no slot, no events
    EXPECT_EQ(f.events.size(), 5U);
}

TEST(ZeroCopyPresenter, ARedrawMakesTheEarlierFenceObsolete) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    f.gl.signal = false; // the redraw's fence never signals
    ASSERT_TRUE(f.pass());
    f.gl.signal = true;
    f.presenter->publish(f.picture(1, 2));
    ASSERT_TRUE(f.pass());
    EXPECT_EQ(f.requeues(0), 0U); // not freed by the first pass's signalled fence
    EXPECT_FALSE(f.pool->fault());
}

TEST(ZeroCopyPresenter, AFailedFenceVoidsEarlierOnesAndFallsBackToFinish) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    f.gl.fail_fence = true;
    ASSERT_TRUE(f.pass());
    f.gl.fail_fence = false;
    f.presenter->publish(f.picture(1, 2));
    ASSERT_TRUE(f.pass());
    EXPECT_EQ(f.gl.finishes, 1U);
    EXPECT_EQ(f.requeues(0), 1U);
    EXPECT_EQ(f.presenter->counters().quarantined, 0U);
}

TEST(ZeroCopyPresenter, WithoutAnyCoverTheLeaseIsQuarantined) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    f.gl.fail_fence = true;
    ASSERT_TRUE(f.pass());
    f.gl.live = false; // no proof either
    f.presenter->publish(f.picture(1, 2));
    ASSERT_TRUE(f.pass());
    EXPECT_EQ(f.requeues(0), 0U);
    EXPECT_EQ(f.presenter->counters().quarantined, 1U);
    EXPECT_EQ(f.pool->owner_of(0), gpu::BufferOwner::quarantined);
    EXPECT_TRUE(f.pool->fault());
}

TEST(ZeroCopyPresenter, WithoutNativeFencesEveryPassIsCoveredByFinish) {
    Fixture f;
    f.gl.native = false;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    ASSERT_TRUE(f.pass());
    f.presenter->publish(f.picture(1, 2));
    ASSERT_TRUE(f.pass());
    EXPECT_EQ(f.requeues(0), 1U);
    EXPECT_EQ(f.gl.finishes, 3U);
    EXPECT_EQ(f.pool->counters().context_proofs, 1U);
}

TEST(ZeroCopyPresenter, ThreeFailedImportsFaultTheGeneration) {
    Fixture f;
    f.gl.fail_imports = 3;
    f.presenter->publish(f.picture(0, 1));
    EXPECT_FALSE(f.pass());
    EXPECT_FALSE(f.pass());
    EXPECT_FALSE(f.pool->fault());
    EXPECT_FALSE(f.pass());
    ASSERT_TRUE(f.pool->fault());
    EXPECT_EQ(f.pool->fault()->code, consumer::GpuRefusal::import_failed);
    EXPECT_TRUE(f.events.empty()); // still retrying: no disposition yet
    f.presenter->detach(9);
    f.presenter->process(f.gl);
    EXPECT_EQ(f.stages(), std::vector<Stage>{Stage::failed}); // reported once
    EXPECT_STREQ(f.events.front().reason, "import_failed");
}

// §16 gate 7: a failure a later pass makes good is not a disposition.
TEST(ZeroCopyPresenter, APictureThatImportsOnTheRetryHasOnlyItsQueuedRecord) {
    Fixture f;
    f.gl.fail_imports = 1;
    f.presenter->publish(f.picture(0, 1));
    EXPECT_FALSE(f.pass());
    ASSERT_TRUE(f.pass());
    f.presenter->clear();
    f.presenter->process(f.gl);
    EXPECT_EQ(f.stages(), std::vector<Stage>{Stage::queued});
}

TEST(ZeroCopyPresenter, ADrawnPictureThatFailsAndNeverSwapsIsFailedOnce) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    EXPECT_TRUE(f.pass(false));
    EXPECT_TRUE(f.pass(false));
    f.presenter->publish(f.picture(1, 2));
    ASSERT_TRUE(f.pass());
    EXPECT_EQ(f.stages(), (std::vector<Stage>{Stage::failed, Stage::queued}));
}

TEST(ZeroCopyPresenter, ADetachedGenerationIsFinishedImportsDestroyedAndNeverUsedAgain) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    auto late = f.picture(1, 2);
    f.presenter->detach(9);
    EXPECT_EQ(f.wakes, 1U);
    f.presenter->publish(late);
    f.presenter->process(f.gl); // the render job
    EXPECT_EQ(f.gl.destroyed, 1U);
    EXPECT_GE(f.gl.finishes, 1U);
    EXPECT_FALSE(f.pass());
    late.slot.reset();
    f.events.clear();
    EXPECT_EQ(f.requeues(0), 1U);
    EXPECT_EQ(f.requeues(1), 1U); // never used
    EXPECT_EQ(f.pool->shutdown(gpu::Clock::now() + std::chrono::seconds{1}), gpu::CapturePool::Teardown::reclaimed);
}

TEST(ZeroCopyPresenter, ADetachDuringAPassWaitsForThatPassesCover) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    const auto draw = f.presenter->prepare(f.gl);
    ASSERT_TRUE(draw);
    f.presenter->detach(9);
    f.presenter->process(f.gl);
    EXPECT_EQ(f.gl.destroyed, 0U);
    f.presenter->drawn(true);
    f.presenter->finish_pass(f.gl);
    EXPECT_EQ(f.gl.destroyed, 1U);
    EXPECT_EQ(f.requeues(0), 1U);
}

TEST(ZeroCopyPresenter, HidingAndClearingReleaseTheDisplayedPicture) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    f.presenter->set_visible(false);
    f.presenter->process(f.gl);
    EXPECT_EQ(f.requeues(0), 1U);
    f.presenter->publish(f.picture(1, 2)); // hidden: not accepted
    EXPECT_EQ(f.requeues(1), 1U);
    f.presenter->set_visible(true);
    f.presenter->publish(f.picture(0, 3));
    ASSERT_TRUE(f.pass());
    f.presenter->clear();
    f.presenter->process(f.gl);
    EXPECT_EQ(f.requeues(0), 2U);
    EXPECT_EQ(f.stages(), (std::vector<Stage>{Stage::queued, Stage::hidden, Stage::queued}));
}

TEST(ZeroCopyPresenter, ReleaseOnALiveContextFinishesAndALostOneKeepsOnlyCoveredLeases) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    f.presenter->release(f.gl);
    EXPECT_EQ(f.requeues(0), 1U);
    EXPECT_EQ(f.gl.destroyed, 1U);
    f.presenter->publish(f.picture(1, 2));
    ASSERT_TRUE(f.pass());
    EXPECT_EQ(f.gl.imports, 2U); // a new graphics generation imports again
    const auto drawing = f.picture(2, 3);
    f.presenter->publish(drawing);
    ASSERT_TRUE(f.presenter->prepare(f.gl)); // 1 is retired by its fence
    EXPECT_EQ(f.requeues(1), 1U);
    f.presenter->context_lost(f.gl); // 2 was used and never covered
    EXPECT_EQ(f.pool->owner_of(2), gpu::BufferOwner::quarantined);
    EXPECT_TRUE(f.pool->fault());
}

// §9 steps 3-4: the lease can be gone long before the render side has run, and
// the pool still must not close its exports under a live import.
TEST(ZeroCopyPresenter, APoolWaitsForTheRenderSideToDestroyItsImports) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    f.presenter->clear();
    f.presenter->process(f.gl); // the stream ended: the last lease is returned
    EXPECT_EQ(f.requeues(0), 1U);
    f.presenter->detach(9);
    EXPECT_TRUE(f.presenter->release_pending());
    EXPECT_EQ(f.shutdown(), gpu::CapturePool::Teardown::pending); // the render job has not run
    EXPECT_TRUE(f.backend->closed.empty());
    f.presenter->process(f.gl);
    EXPECT_EQ(f.gl.destroyed, 1U);
    EXPECT_EQ(f.gl.textures_deleted, 1U);
    EXPECT_FALSE(f.presenter->release_pending());
    EXPECT_EQ(f.shutdown(), gpu::CapturePool::Teardown::reclaimed);
}

TEST(ZeroCopyPresenter, APresenterGoneWithImportsAliveNeverReleasesThePool) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    f.presenter->clear();
    f.presenter->process(f.gl);
    f.presenter.reset();
    EXPECT_EQ(f.pool->shutdown(gpu::Clock::now()), gpu::CapturePool::Teardown::restart_required);
    EXPECT_TRUE(f.backend->closed.empty());
}

TEST(ZeroCopyPresenter, UnderAReplacementContextOnlyTheImageGoesUntilTheOwningGroupDoes) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass()); // context 5
    f.gl.current = 6;      // a replacement that shares nothing with it
    f.presenter->detach(9);
    f.presenter->process(f.gl);
    EXPECT_EQ(f.gl.destroyed, 1U); // the EGLImage, on its own display
    EXPECT_EQ(f.gl.textures_deleted, 0U);
    EXPECT_EQ(f.requeues(0), 1U);  // the lease's fence covered it
    EXPECT_EQ(f.shutdown(), gpu::CapturePool::Teardown::pending); // context 5 may still hold the texture
    f.gl.dead_groups.insert(5);
    f.presenter->process(f.gl);
    EXPECT_EQ(f.gl.textures_deleted, 0U); // it went with its group
    EXPECT_EQ(f.shutdown(), gpu::CapturePool::Teardown::reclaimed);
}

TEST(ZeroCopyPresenter, ASharingContextMayDeleteTheTextures) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    f.gl.current = 6;
    f.gl.groups = {{6, 5}};
    f.presenter->detach(9);
    f.presenter->process(f.gl);
    EXPECT_EQ(f.gl.destroyed, 1U);
    EXPECT_EQ(f.gl.textures_deleted, 1U);
    EXPECT_EQ(f.shutdown(), gpu::CapturePool::Teardown::reclaimed);
}

TEST(ZeroCopyPresenter, AContextLossStillDestroysTheImagesBeforeThePoolIsAcknowledged) {
    Fixture f;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    f.gl.current = 0; // lost, nothing current
    f.presenter->context_lost(f.gl);
    EXPECT_EQ(f.gl.destroyed, 1U);
    EXPECT_EQ(f.gl.textures_deleted, 0U);
    f.presenter->detach(9);
    EXPECT_EQ(f.shutdown(), gpu::CapturePool::Teardown::pending);
    f.gl.dead_groups.insert(5);
    f.gl.current = 8;
    f.presenter->process(f.gl);
    EXPECT_EQ(f.shutdown(), gpu::CapturePool::Teardown::reclaimed);
}

// §11 fence_seen: once per picture, for the pass that first drew it, while it
// is still displayed.
TEST(ZeroCopyPresenter, TheDrawingPassIsObservedOnceWithFencesOrWithFinish) {
    for (const bool native : {true, false}) {
        SCOPED_TRACE(native);
        Fixture f;
        f.gl.native = native;
        f.gl.signal = false;
        f.presenter->publish(f.picture(0, 1));
        ASSERT_TRUE(f.pass());
        if (native) {
            f.pool->poll();
            EXPECT_TRUE(f.seen.empty()); // not signalled yet
            // The pool polls its own duplicate of the fence.
            f.fences->signal_same_file(f.gl.last_fence);
        }
        f.pool->poll();
        EXPECT_EQ(f.seen, std::vector<std::uint64_t>{1});
        ASSERT_TRUE(f.pass()); // a redraw is not observed again
        f.pool->poll();
        EXPECT_EQ(f.seen, std::vector<std::uint64_t>{1});
    }
}

// #305: a pass without a cover leaves that picture unobserved; a redraw is not
// reported as the pass that first drew it.
TEST(ZeroCopyPresenter, ARedrawIsNotObservedInPlaceOfAnUncoveredFirstPass) {
    for (const bool native : {true, false}) {
        SCOPED_TRACE(native);
        Fixture f;
        f.gl.native = native;
        f.gl.signal = false;
        f.gl.fail_fence = native;
        f.gl.live = native; // without native fences: no proof either
        f.presenter->publish(f.picture(0, 1));
        ASSERT_TRUE(f.pass());
        f.gl.fail_fence = false;
        f.gl.live = true;
        ASSERT_TRUE(f.pass()); // covered, but not the first pass
        if (native) {
            f.fences->signal_same_file(f.gl.last_fence);
        }
        f.pool->poll();
        EXPECT_TRUE(f.seen.empty());
        f.presenter->publish(f.picture(1, 2)); // the next picture is observed
        ASSERT_TRUE(f.pass());
        if (native) {
            f.fences->signal_same_file(f.gl.last_fence);
        }
        f.pool->poll();
        EXPECT_EQ(f.seen, std::vector<std::uint64_t>{2});
    }
}

// #305: without a proof at a context release the imports and their pool hold go
// at once; an earlier lease's retirement fence still holds back reclaim.
TEST(ZeroCopyPresenter, AReleaseWithoutProofDestroysImportsAndOnlyFencesHoldReclaim) {
    Fixture f;
    f.gl.signal = false;
    f.presenter->publish(f.picture(0, 1));
    ASSERT_TRUE(f.pass());
    f.presenter->clear();
    f.presenter->process(f.gl); // retired with its fence, not yet signalled
    f.gl.live = false;
    f.presenter->release(f.gl);
    EXPECT_EQ(f.gl.destroyed, 1U);
    EXPECT_EQ(f.gl.textures_deleted, 1U);
    EXPECT_EQ(f.presenter->counters().quarantined, 0U);
    EXPECT_EQ(f.shutdown(), gpu::CapturePool::Teardown::pending);
    f.fences->set(f.gl.last_fence, gpu::FenceStatus::signalled);
    EXPECT_EQ(f.shutdown(), gpu::CapturePool::Teardown::reclaimed);
}

TEST(ZeroCopyPresenter, AVisiblePictureNoPassTakesIsAStall) {
    Fixture f;
    const auto now = std::chrono::steady_clock::now();
    EXPECT_FALSE(f.presenter->render_stalled(now + std::chrono::hours{1}));
    f.presenter->publish(f.picture(0, 1));
    EXPECT_FALSE(f.presenter->render_stalled(now));
    EXPECT_TRUE(f.presenter->render_stalled(now + std::chrono::seconds{1}));
    f.presenter->set_visible(false); // hidden is not a stall
    EXPECT_FALSE(f.presenter->render_stalled(now + std::chrono::hours{1}));
}

} // namespace
} // namespace aa::display::gpu_import
