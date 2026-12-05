// SPDX-License-Identifier: GPL-3.0-or-later
// Route A in the Qt Quick video item (docs/gpu-video.md §5): a QSGRenderNode
// that samples the decoder's imported allocation through samplerExternalOES on
// Qt's OpenGL ES context, with the presenter's lease rules. Every GL call runs
// under a call watchdog; a stuck one, or a visible picture no pass takes for
// 500 ms, is a render fault.
#pragma once

#include "ZeroCopyPresenter.hpp"

#include <aa/consumer/gpu/CallWatchdog.hpp>

#include <QMatrix4x4>
#include <QSGRenderNode>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

class QQuickWindow;
class QOpenGLShaderProgram;

namespace aa::display::quick_video {

// A render fault of the zero-copy presenter: recovery is a restart (§9).
using ZeroCopyFault = std::function<void(std::string_view cause)>;

class ZeroCopyScene final : public std::enable_shared_from_this<ZeroCopyScene> {
public:
    [[nodiscard]] static std::shared_ptr<ZeroCopyScene> create(gpu_import::ZeroCopyPresenter::Observer observer,
                                                               ZeroCopyFault fault);
    ~ZeroCopyScene();

    // §9: armed around Qt's blocking window teardown, which waits for the
    // render thread. Past the watchdog's limit it is a render fault.
    class Teardown final {
    public:
        explicit Teardown(std::shared_ptr<ZeroCopyScene> scene);
        ~Teardown();
        Teardown(const Teardown&) = delete;
        Teardown& operator=(const Teardown&) = delete;

    private:
        const std::shared_ptr<ZeroCopyScene> scene_;
        std::unique_ptr<consumer::gpu::CallWatchdog::Scope> watched_;
    };

    // Any thread.
    [[nodiscard]] gpu_import::ZeroCopyPresenter& presenter() noexcept { return presenter_; }
    // How to ask the item's window for a render pass; cleared before the item
    // goes. Called under the scene's lock.
    void set_wake(std::function<void()> wake);
    // The item's 100 ms check: an owed release is asked for again, and render
    // progress while visible (§9).
    void check_progress();
    void fault(std::string_view cause);
    [[nodiscard]] bool faulted() const noexcept { return faulted_.load(); }

    // Render thread, with Qt's context current.
    void process_pending(); // detaches and releases without drawing
    void render(const QSGRenderNode::RenderState& state, const QSGRenderNode& node, const QMatrix4x4& model,
                QSize viewport);
    void after_rendering();
    void frame_completed(); // Qt submitted the frame the node rendered in
    void swapped();
    void invalidate();

private:
    class Gl;
    ZeroCopyScene(gpu_import::ZeroCopyPresenter::Observer observer, ZeroCopyFault fault);
    void wake();
    void frame_started();
    Gl* current_gl();

    const ZeroCopyFault fault_;
    std::mutex fault_mutex_; // held while fault_ runs
    gpu_import::ZeroCopyPresenter presenter_;
    std::mutex wake_mutex_;
    std::function<void()> wake_;
    std::atomic<bool> faulted_{};
    std::unique_ptr<Gl> gl_; // render thread only
    consumer::gpu::CallWatchdog watchdog_;
    consumer::gpu::CallWatchdog frame_watchdog_;
    consumer::gpu::CallWatchdog teardown_watchdog_;
    std::optional<consumer::gpu::CallWatchdog::Scope> frame_; // render thread only
};

class ZeroCopyNode final : public QSGRenderNode {
public:
    ZeroCopyNode(QQuickWindow* window, std::shared_ptr<ZeroCopyScene> scene);
    ~ZeroCopyNode() override;
    void sync(QRectF rect);
    void prepare() override;
    void render(const RenderState* state) override;
    void releaseResources() override;
    StateFlags changedStates() const override;
    RenderingFlags flags() const override;
    QRectF rect() const override;

private:
    QQuickWindow* const window_;
    const std::shared_ptr<ZeroCopyScene> scene_;
    QMetaObject::Connection after_rendering_;
    QMetaObject::Connection swapped_;
    QMetaObject::Connection frame_end_;
    QMetaObject::Connection invalidated_;
    QRectF rect_;
    QMatrix4x4 model_;
};

} // namespace aa::display::quick_video
