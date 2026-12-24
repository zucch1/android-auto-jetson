// SPDX-License-Identifier: GPL-3.0-or-later

#include "VideoItem.hpp"
#include "LatestUse.hpp"
#include "UploadNode.hpp"

#include <QEvent>
#include <QRunnable>
#include <QMatrix4x4>
#include <QPainter>
#include <QQuickRenderTarget>
#include <QQuickWindow>
#include <QSGRenderNode>

#include <algorithm>
#include <cmath>
#include <optional>

namespace aa::display::quick_video {
namespace {

bool has_opacity(const QQuickItem* item) {
    for (; item; item = item->parentItem()) {
        if (item->opacity() <= 0.0) { return false; }
    }
    return true;
}

int rgb_channel(double value) {
    return static_cast<int>(std::lround(std::clamp(value, 0.0, 255.0)));
}

QImage rgb_image(const MockFrame& frame) {
    const bool bt709 = frame.matrix == Matrix::bt709 ||
        (frame.matrix == Matrix::unspecified && frame.visible_height >= 720);
    const bool full = frame.range == Range::full;
    const double kr = bt709 ? 0.2126 : 0.299;
    const double kb = bt709 ? 0.0722 : 0.114;
    const double kg = 1.0 - kr - kb;
    const double chroma_scale = full ? 1.0 : 255.0 / 224.0;
    QImage image(frame.visible_width, frame.visible_height, QImage::Format_RGB32);
    if (image.isNull()) {
        return image;
    }
    for (int row = 0; row < image.height(); ++row) {
        const auto y = static_cast<std::size_t>(row);
        const auto* luma = frame.bytes.data() + frame.y.offset + y * frame.y.pitch;
        const auto* chroma = frame.bytes.data() + frame.uv.offset + (y / 2) * frame.uv.pitch;
        auto* rgb = reinterpret_cast<QRgb*>(image.scanLine(row));
        for (int x = 0; x < image.width(); ++x) {
            const double l = full ? luma[x] : (luma[x] - 16) * (255.0 / 219.0);
            const auto uv = (x / 2) * 2;
            const double cb = (chroma[uv] - 128) * chroma_scale;
            const double cr = (chroma[uv + 1] - 128) * chroma_scale;
            rgb[x] = qRgb(rgb_channel(l + 2 * (1 - kr) * cr),
                         rgb_channel(l - (2 * kb * (1 - kb) * cb + 2 * kr * (1 - kr) * cr) / kg),
                         rgb_channel(l + 2 * (1 - kb) * cb));
        }
    }
    return image;
}

} // namespace

class VideoItem::Scene final {
public:
    bool publish(MockFrameLease lease) {
        const std::lock_guard lock(mutex_);
        if (hidden_) {
            return false;
        }
        const bool replaced = pending_.has_value();
        pending_.emplace(std::move(lease));
        return replaced;
    }

    void sync() {
        const std::lock_guard lock(mutex_);
        if (pending_) {
            retire();
            displayed_.emplace(std::move(*pending_));
            pending_.reset();
        }
    }

    void draw(QPainter& painter, QRectF rect) {
        const std::lock_guard lock(mutex_);
        if (hidden_ || !displayed_) {
            return;
        }
        if (!image_) {
            displayed_->mark_submitted();
            image_.emplace(rgb_image(displayed_->frame()));
        }
        used_this_pass_ = true;
        // An earlier fence is obsolete as soon as this pass references the lease.
        latest_use_.begin();
        painter.drawImage(rect, *image_);
    }

    void finish_pass() {
        const std::lock_guard lock(mutex_);
        if (used_this_pass_) {
            latest_use_.cover(displayed_->fence_after_pass());
            used_this_pass_ = false;
            if (detach_after_pass_) {
                retire();
            }
        }
    }

    void set_visible(bool visible) {
        const std::lock_guard lock(mutex_);
        hidden_ = !visible;
        if (hidden_) {
            pending_.reset();
            if (used_this_pass_) {
                detach_after_pass_ = true;
            } else {
                retire();
            }
        }
    }

    void invalidate() {
        const std::lock_guard lock(mutex_);
        pending_.reset();
        // With a CPU mock there are no graphics imports or context proofs.
        // A submitted lease whose final draw lacks its fence is quarantined.
        retire();
    }

private:
    void retire() {
        image_.reset();
        if (latest_use_.proof()) {
            std::move(*displayed_).retire(latest_use_.proof());
        }
        displayed_.reset();
        used_this_pass_ = false;
        detach_after_pass_ = false;
        latest_use_ = {};
    }

    std::mutex mutex_;
    std::optional<MockFrameLease> pending_;
    std::optional<MockFrameLease> displayed_;
    std::optional<QImage> image_;
    LatestUse<MockFrameLease::PassFence> latest_use_{};
    bool used_this_pass_{};
    bool detach_after_pass_{};
    bool hidden_{};
};

class VideoItem::Node final : public QSGRenderNode {
public:
    Node(QQuickWindow* window, std::shared_ptr<Scene> scene)
        : window_(window), scene_(std::move(scene)) {
        after_rendering_ = QObject::connect(window_, &QQuickWindow::afterRendering, window_,
            [scene = scene_] { scene->finish_pass(); }, Qt::DirectConnection);
    }

    ~Node() override {
        QObject::disconnect(after_rendering_);
        releaseResources();
    }

    void render(const RenderState* state) override {
        auto* painter = static_cast<QPainter*>(
            window_->rendererInterface()->getResource(window_, QSGRendererInterface::PainterResource));
        if (!painter) {
            return;
        }
        painter->save();
        if (const auto* clip = state->clipRegion()) {
            painter->setClipRegion(*clip, Qt::IntersectClip);
        }
        painter->setTransform(matrix()->toTransform(), true);
        painter->setOpacity(inheritedOpacity());
        scene_->draw(*painter, rect_);
        painter->restore();
    }

    void releaseResources() override { scene_->invalidate(); }
    RenderingFlags flags() const override { return BoundedRectRendering; }
    QRectF rect() const override { return rect_; }

    void sync(QRectF rect) {
        rect_ = rect;
        scene_->sync();
        markDirty(DirtyGeometry | DirtyMaterial);
    }

private:
    QQuickWindow* window_;
    std::shared_ptr<Scene> scene_;
    QMetaObject::Connection after_rendering_;
    QRectF rect_;
};

VideoItem::VideoItem(QQuickItem* parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
    connect(this, &QQuickItem::windowChanged, this, &VideoItem::attach);
    connect(this, &QQuickItem::visibleChanged, this, &VideoItem::update_visibility);
    attach(window());
}

VideoItem::~VideoItem() {
    disconnect(this, &QQuickItem::windowChanged, this, &VideoItem::attach);
    disconnect(this, &QQuickItem::visibleChanged, this, &VideoItem::update_visibility);
    if (observed_window_) { observed_window_->removeEventFilter(this); }
    disconnect(visibility_);
    disconnect(invalidation_);
    if (scene_) {
        scene_->set_visible(false);
    }
    if (upload_) { upload_->set_visible(false); }
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    restore_persistent_scene_graph();
    if (zero_copy_) {
        zero_copy_->set_wake({}); // no further posts to this item
        zero_copy_->presenter().set_visible(false);
    }
#endif
}

#ifdef AA_QUICK_VIDEO_ZERO_COPY
void VideoItem::enable_zero_copy(gpu_import::ZeroCopyPresenter::Observer observer, ZeroCopyFault fault) {
    zero_copy_ = ZeroCopyScene::create(std::move(observer), std::move(fault));
    zero_copy_->set_window(window());
    zero_copy_->set_wake([this] {
        QMetaObject::invokeMethod(this, [this] { wake_zero_copy(); }, Qt::QueuedConnection);
    });
    connect(&zero_copy_progress_, &QTimer::timeout, this, &VideoItem::zero_copy_tick);
    zero_copy_progress_.start(100);
    gate_passes();
    update_visibility();
}

void VideoItem::gate_passes() {
    gate_.reset();
    if (zero_copy_ && window()) {
        gate_ = std::make_unique<PassGate>(window(), [this] {
            if (zero_copy_->presenter().picture_pending()) { update(); }
        });
    }
}

// §9 step 2: the render thread releases a detached or hidden generation even
// when no new frame asks for a pass.
void VideoItem::wake_zero_copy() {
    update();
    unrenderable_retries_ = 0; // something new is owed
    auto* quick_window = window();
    if (!zero_copy_->attached_to(quick_window)) {
        return;
    }
    if (!quick_window->isExposed()) {
        release_unrenderable();
        return;
    }
    post_release_job(quick_window);
}

QRunnable* VideoItem::release_job(const QQuickWindow* quick_window) const {
    return QRunnable::create([scene = zero_copy_, quick_window] { scene->process_pending_in(quick_window); });
}

void VideoItem::post_release_job(QQuickWindow* quick_window) {
    ++release_attempts_;
    quick_window->scheduleRenderJob(release_job(quick_window), QQuickWindow::NoStage);
}

void VideoItem::zero_copy_tick() {
    retry_release();
    zero_copy_->check_progress();
}

// A release still owed (a proof that failed, or a render job Qt deleted when
// the window stopped being renderable) is tried again, once per tick and only
// through the window still attached to the scene.
void VideoItem::retry_release() {
    if (!zero_copy_->presenter().release_pending()) {
        unrenderable_retries_ = 0;
        return;
    }
    auto* quick_window = window();
    if (!zero_copy_->attached_to(quick_window)) {
        return;
    }
    const auto nodes = zero_copy_->nodes(quick_window);
    if (quick_window->isExposed()) {
        unrenderable_retries_ = 0;
        post_release_job(quick_window);
    } else if (nodes.here != 0 && unrenderable_retries_ < kUnrenderableRetries) {
        // Without a node there is nothing an invalidation reaches; one that
        // has not taken within these ticks is not going to.
        ++unrenderable_retries_;
        release_unrenderable();
    }
}

// Qt deletes a render job unrun when the window stopped being renderable
// (stop, disconnect, minimize) and may keep the scene graph, with the lease
// and imports in it.
void VideoItem::release_unrenderable() {
    auto* quick_window = window();
    if (!quick_window || quick_window->isExposed() || !zero_copy_->presenter().release_pending()) {
        return;
    }
    ++release_attempts_;
    const ZeroCopyScene::Teardown watched{zero_copy_};
    if (quick_window->isPersistentSceneGraph()) {
        persistence_disabled_ = quick_window;
        quick_window->setPersistentSceneGraph(false);
    }
    quick_window->releaseResources();
}

// Only the item's own `false` is undone: a host's `true` already stands. Qt
// reports no change of this setting, so a host's own `false`, set while the
// item's was in effect, looks the same and is overwritten here.
void VideoItem::restore_persistent_scene_graph() {
    if (persistence_disabled_ && !persistence_disabled_->isPersistentSceneGraph()) {
        persistence_disabled_->setPersistentSceneGraph(true);
    }
    persistence_disabled_.clear();
}

std::unique_ptr<ZeroCopyScene::Teardown> VideoItem::begin_zero_copy_teardown() {
    return zero_copy_ ? std::make_unique<ZeroCopyScene::Teardown>(zero_copy_) : nullptr;
}
#endif

void VideoItem::enable_upload(UploadObserver observer) {
    upload_ = std::make_shared<UploadScene>(std::move(observer));
    update_visibility();
}

void VideoItem::set_upload_host_visible(bool visible) {
    upload_host_visible_ = visible;
    update_visibility();
}

std::uint64_t VideoItem::publish(const consumer::DecodedFrame& frame) {
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    if (zero_copy_) {
        update_visibility();
        std::uint64_t publication = 0;
        if (frame.gpu) {
            // A picture handed over during a pass can still join it: asking
            // for another one then would redraw it and cost a refresh (#490).
            const bool replaced = zero_copy_->presenter().picture_pending();
            publication = zero_copy_->presenter().publish(*frame.gpu);
            if (!gate_ || gate_->picture(replaced)) { update(); }
        }
        return publication;
    }
#endif
    std::uint64_t publication = 0;
    if (upload_) {
        update_visibility();
        publication = upload_->publish(frame);
        update();
    }
    return publication;
}

void VideoItem::set_upload_pacing(bool on) {
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    if (zero_copy_) { zero_copy_->presenter().set_pacing(on); }
#endif
    if (upload_) { upload_->set_pacing(on); }
}

void VideoItem::clear_upload() {
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    if (zero_copy_) {
        zero_copy_->presenter().clear();
        update();
    }
#endif
    if (upload_) {
        upload_->clear();
        update();
    }
}

#ifdef AA_QUICK_VIDEO_ZERO_COPY
void ZeroCopyItemTestAccess::stop_progress_timer(VideoItem& item) {
    item.zero_copy_progress_.stop();
}

void ZeroCopyItemTestAccess::progress_tick(VideoItem& item) {
    item.zero_copy_tick();
}

void ZeroCopyItemTestAccess::wake(VideoItem& item) {
    item.wake_zero_copy();
}

std::unique_ptr<QRunnable> ZeroCopyItemTestAccess::release_job(VideoItem& item) {
    return std::unique_ptr<QRunnable>{item.release_job(item.window())};
}

std::uint64_t ZeroCopyItemTestAccess::release_attempts(const VideoItem& item) {
    return item.release_attempts_;
}
#endif

UploadScene& UploadSceneTestAccess::scene(VideoItem& item) {
    return *item.upload_;
}

UploadScene::Teardown VideoItem::begin_upload_teardown() {
    return UploadScene::Teardown{upload_};
}

void VideoItem::attach(QQuickWindow* window) {
    if (observed_window_) { observed_window_->removeEventFilter(this); }
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    restore_persistent_scene_graph(); // the window being left keeps its setting
    if (zero_copy_) {
        zero_copy_->set_window(window);
        gate_passes();
    }
#endif
    observed_window_ = window;
    disconnect(visibility_);
    disconnect(invalidation_);
    if (scene_) {
        scene_->set_visible(false);
        scene_.reset();
    }
    if (window) {
        window->installEventFilter(this);
        visibility_ = connect(window, &QWindow::visibilityChanged, this, &VideoItem::update_visibility);
    }
    if (window && window->rendererInterface()->graphicsApi() == QSGRendererInterface::Software) {
        scene_ = std::make_shared<Scene>();
        invalidation_ = connect(window, &QQuickWindow::sceneGraphInvalidated, window,
            [scene = scene_] { scene->invalidate(); }, Qt::DirectConnection);
    }
    update_visibility();
}

bool VideoItem::eventFilter(QObject* watched, QEvent* event) {
    if (watched == observed_window_.data() && event->type() == QEvent::Expose) {
        update_visibility();
    }
    return QQuickItem::eventFilter(watched, event);
}

void VideoItem::update_visibility() {
    auto* quick_window = window();
    const bool visible_window = quick_window && isVisible() && quick_window->isVisible() &&
        quick_window->visibility() != QWindow::Minimized;
    if (upload_) {
        upload_->set_visible(visible_window && upload_host_visible_ && quick_window->isExposed() &&
                             !boundingRect().isEmpty() && has_opacity(this));
    }
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    // release_unrenderable() turned persistence off only to release while the
    // window could not render: later releases must not wipe the scene graph.
    if (quick_window && quick_window->isExposed()) {
        restore_persistent_scene_graph();
    }
    if (zero_copy_) {
        zero_copy_->presenter().set_visible(visible_window && zero_copy_->attached_to(quick_window) &&
                                            upload_host_visible_ && quick_window->isExposed() &&
                                            !boundingRect().isEmpty() && has_opacity(this));
    }
#endif
    if (scene_) {
        // The software prototype also supports an offscreen render-control target.
        scene_->set_visible(visible_window ||
            (quick_window && isVisible() && !quick_window->renderTarget().isNull()));
    }
}

void VideoItem::publish(MockFrameLease lease) {
    if (scene_) {
        if (scene_->publish(std::move(lease))) {
            ++superseded_;
        }
        update();
    }
}

std::uint64_t VideoItem::superseded() const {
    return superseded_;
}

void VideoItem::set_source_crop(QRectF crop) {
    crop = crop.intersected(QRectF(0, 0, 1, 1));
    if (crop.isEmpty()) crop = QRectF(0, 0, 1, 1);
    if (crop == crop_) return;
    crop_ = crop;
    update();
}

QSGNode* VideoItem::updatePaintNode(QSGNode* old, UpdatePaintNodeData*) {
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    if (zero_copy_) {
        // Qt can synchronize the destination before it cleans up the old node.
        if (!zero_copy_->attached_to(window())) {
            Q_ASSERT(!old); // Qt leaves the node with its original window.
            return nullptr;
        }
        auto* node = old ? static_cast<ZeroCopyNode*>(old) : new ZeroCopyNode(window(), zero_copy_);
        node->sync(boundingRect(), crop_);
        return node;
    }
#endif
    if (upload_) {
        auto* node = old ? static_cast<UploadNode*>(old) : new UploadNode(window(), upload_);
        node->sync(boundingRect(), crop_);
        return node;
    }
    if (!scene_) {
        delete old;
        return nullptr;
    }
    auto* node = old ? static_cast<Node*>(old) : new Node(window(), scene_);
    node->sync(boundingRect());
    return node;
}

} // namespace aa::display::quick_video
