// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "MockFrameLease.hpp"
#include "UploadNode.hpp"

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
    void publish(const consumer::DecodedFrame& frame);
    void clear_upload();
    [[nodiscard]] std::uint64_t superseded() const;

private:
    class Scene;
    class Node;

    void attach(QQuickWindow* window);
    void update_visibility();
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override;

    std::shared_ptr<Scene> scene_;
    std::shared_ptr<UploadScene> upload_;
    QMetaObject::Connection visibility_;
    QMetaObject::Connection invalidation_;
    std::uint64_t superseded_{};
};

} // namespace aa::display::quick_video
