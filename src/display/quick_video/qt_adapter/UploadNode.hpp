// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/Decode.hpp>

#include <QMatrix4x4>
#include <QSGRenderNode>
#include <atomic>
#include <functional>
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
};

using UploadObserver = std::function<void(const UploadEvent&)>;

class UploadScene final {
public:
    explicit UploadScene(UploadObserver observer);
    ~UploadScene();
    // Returns the publication token its events carry (0: not an upload frame).
    std::uint64_t publish(const consumer::DecodedFrame& frame);
    void set_visible(bool visible);
    void clear();
    // #290: a pacing log is set (GUI thread). Off, publications carry no
    // token and pacing-only event times are not taken.
    void set_pacing(bool on) { pacing_.store(on, std::memory_order_relaxed); }
    [[nodiscard]] bool pacing() const { return pacing_.load(std::memory_order_relaxed); }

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

private:
    friend class UploadNode;
    friend struct UploadSceneTestAccess; // #290 tests: clock, checkpoint, progress
    class Watchdog;
    void fault(const char* reason);
    void draw_started(bool consuming);
    void expect_swap();
    // Pacing-only event time (#290): clock_ when a test set one.
    [[nodiscard]] std::uint64_t pacing_now() const;

    const UploadObserver observer_;
    std::mutex mutex_;
    std::optional<consumer::DecodedFrame> pending_;
    std::uint64_t pending_publication_{};
    std::uint64_t next_publication_{};
    bool visible_{};
    bool detach_{};
    std::atomic<bool> faulted_{};
    std::atomic<bool> pacing_{};
    std::function<std::uint64_t()> clock_;
    // publish's calls to watchdog_->expect_frame() while pacing (a test checkpoint).
    std::uint64_t frames_expected_{};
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
