// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "MockFrameLease.hpp"
#include "UploadNode.hpp"

#include <QPointer>
#include <QQuickItem>
#include <QRunnable>
#include <QTimer>

#include <memory>

#ifdef AA_QUICK_VIDEO_ZERO_COPY
#include "PassGate.hpp"
#include "ZeroCopyNode.hpp"
#endif

namespace aa::display::quick_video {

// Host prototype for the software scene graph. All item calls are made on the
// GUI thread. Publishing consumes the lease even if the item cannot draw it.
// The producer stops publishing from the old pool before publishing a new size.
class VideoItem final : public QQuickItem {
public:
    explicit VideoItem(QQuickItem* parent = nullptr);
    ~VideoItem() override;

    void publish(MockFrameLease lease);
    // Configure before the item has a scene-graph node.
    void enable_upload(UploadObserver observer);
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    // Route A (docs/gpu-video.md §5): publications with DecodedFrame::gpu are
    // sampled from their leased allocation. Configure before the item has a
    // scene-graph node; the upload visibility and clear calls apply to it.
    void enable_zero_copy(gpu_import::ZeroCopyPresenter::Observer observer, ZeroCopyFault fault);
    [[nodiscard]] std::shared_ptr<ZeroCopyScene> zero_copy_scene() const { return zero_copy_; }
    // Held around the window's teardown (nothing without route A).
    [[nodiscard]] std::unique_ptr<ZeroCopyScene::Teardown> begin_zero_copy_teardown();
#endif
    void set_upload_host_visible(bool visible);
    // The part of each frame to draw, normalized to the frame (default: all
    // of it). It is scaled onto the item's whole rectangle, and samples never
    // reach outside it (review of #351: stream margins are cropped).
    void set_source_crop(QRectF crop);
    // Returns the publication token its UploadEvents carry (0: none).
    std::uint64_t publish(const consumer::DecodedFrame& frame);
    void clear_upload();
    // #290: whether publications carry pacing tokens and times (a pacing log is set).
    void set_upload_pacing(bool on);
    [[nodiscard]] UploadScene::Teardown begin_upload_teardown();
    [[nodiscard]] std::uint64_t superseded() const;

private:
    friend struct UploadSceneTestAccess;
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    friend struct ZeroCopyItemTestAccess;
#endif
    class Scene;
    class Node;

    void attach(QQuickWindow* window);
    void update_visibility();
    bool eventFilter(QObject* watched, QEvent* event) override;
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override;

    std::shared_ptr<Scene> scene_;
    std::shared_ptr<UploadScene> upload_;
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    void gate_passes(); // the zero-copy window's updates (#490)
    void wake_zero_copy();
    void zero_copy_tick(); // the 100 ms progress timer
    void retry_release();
    [[nodiscard]] QRunnable* release_job(const QQuickWindow* window) const; // for `window`, the item's now
    void post_release_job(QQuickWindow* window);
    // A window that cannot render runs no render job: its scene graph is
    // invalidated instead, which releases on the render thread (§9).
    void release_unrenderable();
    void restore_persistent_scene_graph();
    QPointer<QQuickWindow> persistence_disabled_; // by release_unrenderable()
    // Ticks that retry the release of an unexposed window: 1 s of them.
    static constexpr unsigned kUnrenderableRetries = 10;
    unsigned unrenderable_retries_{};
    std::uint64_t release_attempts_{}; // render jobs posted and scene graphs released
    std::shared_ptr<ZeroCopyScene> zero_copy_;
    std::unique_ptr<PassGate> gate_;
    QTimer zero_copy_progress_;
#endif
    QPointer<QQuickWindow> observed_window_;
    QMetaObject::Connection visibility_;
    QMetaObject::Connection invalidation_;
    std::uint64_t superseded_{};
    QRectF crop_{0, 0, 1, 1};
    bool upload_host_visible_{true};
};

#ifdef AA_QUICK_VIDEO_ZERO_COPY
// Lets a test run the progress timer's ticks itself and count what they ask for.
struct ZeroCopyItemTestAccess {
    static void stop_progress_timer(VideoItem& item);
    static void progress_tick(VideoItem& item);
    static void wake(VideoItem& item); // as a detach or clear asks, without the queue
    // The render job the item would schedule on its window now, to run later.
    [[nodiscard]] static std::unique_ptr<QRunnable> release_job(VideoItem& item);
    [[nodiscard]] static std::uint64_t release_attempts(const VideoItem& item);
};
#endif

} // namespace aa::display::quick_video
