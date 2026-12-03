// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "MockFrameLease.hpp"
#include "UploadNode.hpp"

#include <QPointer>
#include <QQuickItem>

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
    void set_upload_host_visible(bool visible);
    // Returns the publication token its UploadEvents carry (0: none).
    std::uint64_t publish(const consumer::DecodedFrame& frame);
    void clear_upload();
    // #290: whether publications carry pacing tokens and times (a pacing log is set).
    void set_upload_pacing(bool on);
    [[nodiscard]] UploadScene::Teardown begin_upload_teardown();
    [[nodiscard]] std::uint64_t superseded() const;
    // Tests (#290): the upload scene, when enabled.
    [[nodiscard]] const std::shared_ptr<UploadScene>& upload_scene() const { return upload_; }

private:
    class Scene;
    class Node;

    void attach(QQuickWindow* window);
    void update_visibility();
    bool eventFilter(QObject* watched, QEvent* event) override;
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override;

    std::shared_ptr<Scene> scene_;
    std::shared_ptr<UploadScene> upload_;
    QPointer<QQuickWindow> observed_window_;
    QMetaObject::Connection visibility_;
    QMetaObject::Connection invalidation_;
    std::uint64_t superseded_{};
    bool upload_host_visible_{true};
};

} // namespace aa::display::quick_video
