// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/Decode.hpp>

#include <QMatrix4x4>
#include <QSGRenderNode>
#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

class QQuickWindow;

namespace aa::display::quick_video {

struct UploadEvent final {
    enum class Stage { queued, fence_seen, superseded, hidden, dropped, failed, quarantined, fault };
    Stage stage{};
    consumer::DecodedFrame frame{};
    std::uint64_t drawn_ns{};
    std::uint64_t observed_ns{};
    unsigned gl_uploads{};
    const char* reason{};
    // #282: the publication this event is about (UploadScene::publish), and
    // for `superseded` the publication that actually replaced it; observed_ns
    // is then the replacement time.
    std::uint64_t publication{};
    std::uint64_t by_publication{};
    std::uint64_t by_frame{};
    std::uint64_t by_timestamp_ns{};
    // fence_seen: observations dropped undelivered just before this one (the
    // backlog was full while telemetry stalled), so the log is incomplete (#292).
    std::uint64_t observations_lost{};
};

using UploadObserver = std::function<void(const UploadEvent&)>;

class UploadScene;
class VideoItem;

// Test seam (#292): drive the watchdog's fence-observation paths without a GPU.
struct UploadSceneTestAccess final {
    // Queues `event` as a pending fence observation. Calling the result marks
    // the fence signalled; the watchdog then reports the observation.
    static std::function<void()> watch_pending_fence(UploadScene& scene, UploadEvent event);
    static void confirm_context_finished(UploadScene& scene);
    // What the render thread does after a swap or context release.
    static void deliver_observations(UploadScene& scene);
    static std::size_t pending_fences(UploadScene& scene);
    static UploadScene& scene(VideoItem& item); // The item's upload scene (enable_upload first).
};

class UploadScene final {
public:
    explicit UploadScene(UploadObserver observer);
    ~UploadScene();
    // Returns the publication token its events carry (0: not an upload frame).
    std::uint64_t publish(const consumer::DecodedFrame& frame);
    void set_visible(bool visible);
    void clear();

    // Keep the scene and its watchdog alive across Qt's native window deletion.
    class Teardown final {
    public:
        explicit Teardown(std::shared_ptr<UploadScene> scene);
        ~Teardown();
        Teardown(const Teardown&) = delete;
        Teardown& operator=(const Teardown&) = delete;

    private:
        const std::shared_ptr<UploadScene> scene_;
    };

    struct Pending final {
        std::optional<consumer::DecodedFrame> frame;
        bool detach{};
        bool hidden{};
        std::uint64_t publication{};
    };
    Pending take();
    void emit_event(const UploadEvent& event) const;
    [[nodiscard]] bool faulted() const { return faulted_.load(); }
    // Fence observations dropped undelivered: backlog overflow while telemetry
    // stalled, plus any still queued when the scene is destroyed (#292).
    // Stays readable after the scene is gone.
    [[nodiscard]] std::shared_ptr<const std::atomic<std::uint64_t>> lost_observations() const {
        return lost_observations_;
    }

private:
    friend class UploadNode;
    friend struct UploadSceneTestAccess;
    class Watchdog;
    void fault(const char* reason);
    void draw_started(bool consuming);
    void expect_swap();

    const UploadObserver observer_;
    std::mutex mutex_;
    std::optional<consumer::DecodedFrame> pending_;
    std::uint64_t pending_publication_{};
    std::uint64_t next_publication_{};
    bool visible_{};
    bool detach_{};
    std::atomic<bool> faulted_{};
    // Declared before watchdog_, which counts its final drops on destruction.
    const std::shared_ptr<std::atomic<std::uint64_t>> lost_observations_{
        std::make_shared<std::atomic<std::uint64_t>>(0)};
    std::unique_ptr<Watchdog> watchdog_;
};

class UploadNode final : public QSGRenderNode {
public:
    UploadNode(QQuickWindow* window, std::shared_ptr<UploadScene> scene);
    ~UploadNode() override;
    void sync(QRectF rect);
    void prepare() override;
    void render(const RenderState* state) override;
    void releaseResources() override;
    StateFlags changedStates() const override;
    RenderingFlags flags() const override;
    QRectF rect() const override;

private:
    class Renderer;
    QQuickWindow* const window_;
    const std::shared_ptr<UploadScene> scene_;
    std::unique_ptr<Renderer> renderer_;
    QMetaObject::Connection after_rendering_;
    QMetaObject::Connection swapped_;
    QMetaObject::Connection invalidated_;
    QRectF rect_;
    QMatrix4x4 model_;
};

} // namespace aa::display::quick_video
