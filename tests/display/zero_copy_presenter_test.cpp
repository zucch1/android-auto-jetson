// SPDX-License-Identifier: GPL-3.0-or-later
// The route A presenter's ownership rules (docs/gpu-video.md §4, §5, §9, §16
// gate 3) with a fake GL side and a real CapturePool.
#include "../consumer/gpu/GpuFakes.hpp"

#include "ZeroCopyPresenter.hpp"

#include <gtest/gtest.h>

#include <map>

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
        return Import{++next_image, static_cast<std::uint32_t>(next_image)};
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
    void destroy(const Import&) override { ++destroyed; }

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
    unsigned destroyed{};
    std::uintptr_t next_image{};
    int last_fence{-1};
    std::vector<std::uint64_t> imported_allocations;
};

struct Fixture {
    std::shared_ptr<test::FakeBackend> backend = std::make_shared<test::FakeBackend>();
    std::shared_ptr<test::FakeFences> fences = std::make_shared<test::FakeFences>();
    std::shared_ptr<gpu::CapturePool> pool;
    std::vector<PresenterEvent> events;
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
    EXPECT_EQ(f.stages(), std::vector<Stage>{Stage::failed}); // reported once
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
    f.presenter->context_lost(); // 2 was used and never covered
    EXPECT_EQ(f.pool->owner_of(2), gpu::BufferOwner::quarantined);
    EXPECT_TRUE(f.pool->fault());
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
