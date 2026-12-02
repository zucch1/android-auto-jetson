// SPDX-License-Identifier: GPL-3.0-or-later

#include "qt_adapter/VideoItem.hpp"

#include <QGuiApplication>
#include <QQuickRenderControl>
#include <QQuickRenderTarget>
#include <QQuickWindow>
#include <QThread>

#include <gtest/gtest.h>

#include <future>
#include <thread>

namespace aa::display::quick_video {
namespace {

MockFrame pattern() {
    return {4, 4, 3, 3, {2, 7}, {30, 8},
        {0, 0, 16, 235, 81, 0, 0, 0, 0, 64, 126, 81, 0, 0, 0, 0,
         126, 235, 16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
         128, 128, 90, 240, 0, 0, 0, 0, 128, 128, 128, 128},
        Matrix::bt601, Range::limited};
}

MockFrameLease acquire(const std::shared_ptr<MockPool>& pool, const std::shared_ptr<MockFrameProbe>& probe,
                       MockFrame frame = pattern()) {
    return std::get<MockFrameLease>(pool->acquire(std::move(frame), probe));
}

void poll(const std::shared_ptr<MockPool>& pool) {
    std::thread owner([&] { pool->poll_retirements(); });
    owner.join();
}

class QuickVideo : public testing::Test {
protected:
    void SetUp() override
    {
        window.resize(3, 3);
        window.show();
        item = std::make_unique<VideoItem>(window.contentItem());
        item->setSize(QSizeF(3, 3));
    }

    QImage render() { return window.grabWindow(); }

    QQuickWindow window;
    std::unique_ptr<VideoItem> item;
    std::shared_ptr<MockPool> pool = MockPool::create();
};

TEST_F(QuickVideo, LatestWinsAndDrawsCroppedStridedLimitedRangePattern) {
    const auto replaced = std::make_shared<MockFrameProbe>();
    const auto drawn = std::make_shared<MockFrameProbe>();
    item->publish(acquire(pool, replaced));
    item->publish(acquire(pool, drawn));

    EXPECT_EQ(item->superseded(), 1U);
    EXPECT_EQ(replaced->releases, 1U);
    EXPECT_EQ(replaced->passes, 0U);

    const auto pixels = render();
    ASSERT_EQ(pixels.size(), QSize(3, 3));
    EXPECT_EQ(pixels.pixel(0, 0), qRgb(0, 0, 0));
    EXPECT_EQ(pixels.pixel(1, 0), qRgb(255, 255, 255));
    EXPECT_EQ(pixels.pixel(2, 0), qRgb(254, 0, 0));
    EXPECT_EQ(pixels.pixel(0, 1), qRgb(56, 56, 56));
    EXPECT_EQ(pixels.pixel(1, 1), qRgb(128, 128, 128));
    EXPECT_EQ(pixels.pixel(1, 2), qRgb(255, 255, 255));
    EXPECT_EQ(pixels.pixel(2, 2), qRgb(0, 0, 0));
    ASSERT_GE(drawn->passes, 1U);
    poll(pool);
    EXPECT_EQ(drawn->releases, 0U);
    const auto pending = std::make_shared<MockFrameProbe>();
    item->publish(acquire(pool, pending));
    item.reset();
    poll(pool);
    poll(pool);
    EXPECT_EQ(drawn->releases, 1U);
    EXPECT_EQ(pending->releases, 1U);
    EXPECT_EQ(pending->passes, 0U);
}

TEST_F(QuickVideo, RedrawUpdatesLatestUseAndSizeChangeDoesNotWaitForOldFence) {
    const auto old = std::make_shared<MockFrameProbe>();
    old->auto_signal = false;
    item->publish(acquire(pool, old));
    ASSERT_FALSE(render().isNull());
    const auto first = old->passes.load();
    ASSERT_GE(first, 1U);
    old->completed_pass = first;
    item->setX(1);
    ASSERT_FALSE(render().isNull());
    const auto last = old->passes.load();
    ASSERT_GT(last, first);

    const auto next_pool = MockPool::create();
    const auto next = std::make_shared<MockFrameProbe>();
    MockFrame resized{2, 2, 2, 2, {0, 3}, {6, 2}, {90, 90, 0, 90, 90, 0, 128, 128},
                      Matrix::bt709, Range::full};
    item->setX(0);
    item->setSize(QSizeF(2, 2));
    item->publish(acquire(next_pool, next, std::move(resized)));
    const auto pixels = render();
    ASSERT_FALSE(pixels.isNull());
    EXPECT_EQ(pixels.pixel(1, 1), qRgb(90, 90, 90));
    EXPECT_GE(next->passes, 1U);
    EXPECT_EQ(old->polls, 0U);
    poll(pool);
    EXPECT_EQ(old->polls, 1U);
    EXPECT_EQ(old->releases, 0U);
    old->completed_pass = last;
    poll(pool);
    EXPECT_EQ(old->releases, 1U);
    EXPECT_EQ(old->passes, last);
    item.reset();
    poll(next_pool);
    EXPECT_EQ(next->releases, 1U);
}

TEST_F(QuickVideo, HidingReturnsPendingAndRetiresDisplayed) {
    const auto drawn = std::make_shared<MockFrameProbe>();
    const auto pending = std::make_shared<MockFrameProbe>();
    const auto hidden = std::make_shared<MockFrameProbe>();
    item->publish(acquire(pool, drawn));
    ASSERT_FALSE(render().isNull());
    const auto last = drawn->passes.load();
    ASSERT_GE(last, 1U);
    item->publish(acquire(pool, pending));
    window.hide();
    item->publish(acquire(pool, hidden));
    poll(pool);
    EXPECT_EQ(drawn->releases, 1U);
    EXPECT_EQ(pending->releases, 1U);
    EXPECT_EQ(hidden->releases, 1U);
    EXPECT_EQ(pending->passes, 0U);
    EXPECT_EQ(hidden->passes, 0U);
    window.show();
    ASSERT_FALSE(render().isNull());
    EXPECT_EQ(drawn->passes, last);
    const auto shown = std::make_shared<MockFrameProbe>();
    item->publish(acquire(pool, shown));
    ASSERT_FALSE(render().isNull());
    EXPECT_GE(shown->passes, 1U);
    item.reset();
    poll(pool);
    EXPECT_EQ(shown->releases, 1U);
}

TEST_F(QuickVideo, FailedLatestFenceQuarantinesDespiteEarlierCompletion) {
    const auto drawn = std::make_shared<MockFrameProbe>();
    item->publish(acquire(pool, drawn));
    ASSERT_FALSE(render().isNull());
    const auto first = drawn->passes.load();
    ASSERT_GE(first, 1U);
    drawn->fail_next_fence = true;
    item->setX(1);
    ASSERT_FALSE(render().isNull());
    ASSERT_EQ(drawn->passes, first + 1);
    item.reset();
    poll(pool);
    EXPECT_EQ(drawn->releases, 0U);
    EXPECT_EQ(drawn->quarantines, 1U);
    EXPECT_EQ(pool->lease_dropped_unfenced(), 1U);
    const auto refused = pool->acquire(pattern(), std::make_shared<MockFrameProbe>());
    EXPECT_EQ(std::get<LeaseError>(refused), LeaseError::generation_faulted);
}

void expect_quarantined(const std::shared_ptr<MockPool>& pool, const std::shared_ptr<MockFrameProbe>& probe) {
    poll(pool);
    EXPECT_EQ(probe->releases, 0U);
    EXPECT_EQ(probe->quarantines, 1U);
    EXPECT_EQ(pool->lease_dropped_unfenced(), 1U);
    const auto refused = pool->acquire(pattern(), std::make_shared<MockFrameProbe>());
    ASSERT_TRUE(std::holds_alternative<LeaseError>(refused));
    EXPECT_EQ(std::get<LeaseError>(refused), LeaseError::generation_faulted);
}

TEST(QuickVideoLease, EarlierProofDoesNotCoverLaterPendingPass) {
    const auto pool = MockPool::create();
    const auto probe = std::make_shared<MockFrameProbe>();
    auto lease = acquire(pool, probe);
    lease.mark_submitted();
    const auto earlier = lease.fence_after_pass();
    ASSERT_TRUE(earlier);
    probe->auto_signal = false;
    ASSERT_TRUE(lease.fence_after_pass());
    std::move(lease).retire(earlier);
    expect_quarantined(pool, probe);
}

TEST(QuickVideoLease, EarlierProofDoesNotCoverLaterFailedPass) {
    const auto pool = MockPool::create();
    const auto probe = std::make_shared<MockFrameProbe>();
    auto lease = acquire(pool, probe);
    lease.mark_submitted();
    const auto earlier = lease.fence_after_pass();
    ASSERT_TRUE(earlier);
    probe->fail_next_fence = true;
    ASSERT_FALSE(lease.fence_after_pass());
    std::move(lease).retire(earlier);
    expect_quarantined(pool, probe);
}

TEST(QuickVideoLease, FailedProofQuarantinesSubmittedLease) {
    const auto pool = MockPool::create();
    const auto probe = std::make_shared<MockFrameProbe>();
    auto lease = acquire(pool, probe);
    lease.mark_submitted();
    probe->fail_next_fence = true;
    const auto failed = lease.fence_after_pass();
    ASSERT_FALSE(failed);
    std::move(lease).retire(failed);
    expect_quarantined(pool, probe);
}

TEST(QuickVideoLease, ForeignProofDoesNotCoverAnAllocationWithTheSamePassNumber) {
    const auto pool = MockPool::create();
    auto other = acquire(pool, std::make_shared<MockFrameProbe>());
    other.mark_submitted();
    const auto foreign = other.fence_after_pass();
    ASSERT_TRUE(foreign);

    const auto probe = std::make_shared<MockFrameProbe>();
    auto lease = acquire(pool, probe);
    lease.mark_submitted();
    ASSERT_TRUE(lease.fence_after_pass());
    std::move(lease).retire(foreign);
    expect_quarantined(pool, probe);
    std::move(other).retire(foreign);
    poll(pool);
}

TEST(QuickVideoLease, EarlierGenerationProofDoesNotCoverAReusedSlot) {
    const auto old_pool = MockPool::create();
    const auto old_probe = std::make_shared<MockFrameProbe>();
    auto old_lease = acquire(old_pool, old_probe);
    old_lease.mark_submitted();
    const auto earlier = old_lease.fence_after_pass();
    ASSERT_TRUE(earlier);
    std::move(old_lease).retire(earlier);
    poll(old_pool);
    ASSERT_EQ(old_probe->releases, 1U);

    for (const auto& pool : {MockPool::create(), old_pool}) {
        // The first free slot is reused after this unused lease is returned.
        acquire(pool, std::make_shared<MockFrameProbe>()).return_unused();
        const auto probe = std::make_shared<MockFrameProbe>();
        auto lease = acquire(pool, probe);
        lease.mark_submitted();
        ASSERT_TRUE(lease.fence_after_pass());
        std::move(lease).retire(earlier);
        expect_quarantined(pool, probe);
    }
}

TEST(QuickVideoLease, OnlyTheLatestProofReleasesOnceItSignals) {
    const auto pool = MockPool::create();
    const auto probe = std::make_shared<MockFrameProbe>();
    auto lease = acquire(pool, probe);
    lease.mark_submitted();
    ASSERT_TRUE(lease.fence_after_pass());
    probe->auto_signal = false;
    const auto latest = lease.fence_after_pass();
    ASSERT_TRUE(latest);
    std::move(lease).retire(latest);
    poll(pool);
    EXPECT_EQ(probe->releases, 0U);
    probe->completed_pass = 2;
    poll(pool);
    poll(pool);
    EXPECT_EQ(probe->releases, 1U);
    EXPECT_EQ(probe->quarantines, 0U);
}

TEST(QuickVideoLease, AProbeCannotServeTwoAllocations) {
    const auto pool = MockPool::create();
    const auto other_pool = MockPool::create();
    const auto probe = std::make_shared<MockFrameProbe>();
    auto lease = acquire(pool, probe);
    EXPECT_EQ(std::get<LeaseError>(other_pool->acquire(pattern(), probe)), LeaseError::probe_already_used);
    std::move(lease).return_unused();
    EXPECT_EQ(std::get<LeaseError>(pool->acquire(pattern(), probe)), LeaseError::probe_already_used);
}

TEST(QuickVideoLease, ThreeCreditsAndErroredFenceNeverReleases) {
    const auto pool = MockPool::create();
    const auto pending = std::make_shared<MockFrameProbe>();
    const auto unused = std::make_shared<MockFrameProbe>();
    auto submitted = acquire(pool, pending);
    auto first = acquire(pool, unused);
    auto second = acquire(pool, std::make_shared<MockFrameProbe>());
    submitted.mark_submitted();
    const auto proof = submitted.fence_after_pass();
    std::move(submitted).retire(proof);

    EXPECT_EQ(std::get<LeaseError>(pool->acquire(pattern(), unused)), LeaseError::credits_exhausted);
    std::move(first).return_unused();
    EXPECT_EQ(unused->releases, 1U);
    pending->fence_error = true;
    poll(pool);
    poll(pool);
    EXPECT_EQ(pending->releases, 0U);
    EXPECT_EQ(pending->quarantines, 1U);
}

TEST(QuickVideoLease, RefusesUnsupportedColourAndInvalidPlane) {
    const auto pool = MockPool::create();
    const auto probe = std::make_shared<MockFrameProbe>();
    auto frame = pattern();
    frame.transfer = Transfer::pq;
    EXPECT_EQ(std::get<LeaseError>(pool->acquire(std::move(frame), probe)), LeaseError::colour_unsupported);
    frame = pattern();
    frame.uv.pitch = 64;
    EXPECT_EQ(std::get<LeaseError>(pool->acquire(std::move(frame), probe)), LeaseError::invalid_layout);
}

TEST(QuickVideoControl, RenderThreadInvalidationRetiresDisplayedAndReturnsMailboxLease) {
    QImage target(3, 3, QImage::Format_RGB32);
    QQuickRenderControl control;
    QQuickWindow window(&control);
    window.setGeometry(0, 0, 3, 3);
    window.setRenderTarget(QQuickRenderTarget::fromPaintDevice(&target));

    VideoItem item(window.contentItem());
    item.setSize(QSizeF(3, 3));
    const auto pool = MockPool::create();
    const auto drawn = std::make_shared<MockFrameProbe>();
    const auto replaced = std::make_shared<MockFrameProbe>();
    const auto pending = std::make_shared<MockFrameProbe>();

    QThread render_thread;
    QObject renderer;
    renderer.moveToThread(&render_thread);
    control.prepareThread(&render_thread);
    render_thread.start();

    bool rendered_on_worker = false;
    QObject::connect(&window, &QQuickWindow::afterRendering, &window, [&] {
        rendered_on_worker = QThread::currentThread() == &render_thread;
    }, Qt::DirectConnection);
    const auto on_render_thread = [&](auto work) {
        auto done = std::make_shared<std::promise<void>>();
        auto result = done->get_future();
        QMetaObject::invokeMethod(&renderer, [work, done] {
            work();
            done->set_value();
        }, Qt::QueuedConnection);
        result.get();
    };
    const auto render = [&] {
        control.polishItems();
        on_render_thread([&] {
            control.sync();
            control.render();
        });
    };

    std::jthread owner([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            pool->poll_retirements();
            std::this_thread::yield();
        }
    });
    item.publish(acquire(pool, replaced));
    render();
    item.publish(acquire(pool, drawn));
    render();
    item.publish(acquire(pool, pending));
    on_render_thread([&] { control.invalidate(); });
    owner.request_stop();
    owner.join();
    poll(pool);
    render_thread.quit();
    render_thread.wait();

    EXPECT_TRUE(rendered_on_worker);
    EXPECT_GE(replaced->passes, 1U);
    EXPECT_GE(drawn->passes, 1U);
    EXPECT_EQ(replaced->releases, 1U);
    EXPECT_EQ(drawn->releases, 1U);
    EXPECT_EQ(pending->releases, 1U);
    EXPECT_EQ(pending->passes, 0U);
}

} // namespace
} // namespace aa::display::quick_video

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    const QGuiApplication app(argc, argv);
    return RUN_ALL_TESTS();
}
