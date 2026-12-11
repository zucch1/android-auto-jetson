// SPDX-License-Identifier: GPL-3.0-or-later
#include "UploadNode.hpp"

#include "LatestUse.hpp"
#include "UploadColour.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <QMatrix4x4>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QQuickWindow>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <linux/sync_file.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace aa::display::quick_video {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

enum class Coverage { pending, covered, failed };

struct Fence final {
    explicit Fence(int descriptor) : fd(descriptor) {}
    ~Fence() { if (fd >= 0) { close(fd); } }
    const int fd;
    const Clock::time_point inserted{Clock::now()};
    std::atomic<Coverage> status{Coverage::pending};
};

bool context_live(QOpenGLContext* context, QOpenGLExtraFunctions& gl) {
    if (!context || QOpenGLContext::currentContext() != context || !context->isValid() ||
        gl.glGetError() != GL_NO_ERROR) {
        return false;
    }
    const bool robustness = context->hasExtension("GL_KHR_robustness") ||
        context->hasExtension("GL_ARB_robustness") || context->hasExtension("GL_EXT_robustness");
    const auto version = context->format().version();
    if (!robustness && (context->isOpenGLES() ? version < std::pair{3, 2} : version < std::pair{4, 5})) {
        return true;
    }
    using ResetStatus = GLenum (*)();
    auto reset = reinterpret_cast<ResetStatus>(context->getProcAddress("glGetGraphicsResetStatus"));
    if (!reset) {
        reset = reinterpret_cast<ResetStatus>(context->getProcAddress("glGetGraphicsResetStatusKHR"));
    }
    if (!reset) {
        reset = reinterpret_cast<ResetStatus>(context->getProcAddress("glGetGraphicsResetStatusARB"));
    }
    if (!reset) {
        reset = reinterpret_cast<ResetStatus>(context->getProcAddress("glGetGraphicsResetStatusEXT"));
    }
    return reset && reset() == GL_NO_ERROR && gl.glGetError() == GL_NO_ERROR;
}

std::shared_ptr<Fence> fence_after_pass(QOpenGLContext* context, QOpenGLExtraFunctions& gl) {
    const auto display = eglGetCurrentDisplay();
    const auto* extensions = display == EGL_NO_DISPLAY ? nullptr : eglQueryString(display, EGL_EXTENSIONS);
    if (!extensions || !QByteArray(extensions).split(' ').contains("EGL_ANDROID_native_fence_sync")) {
        // GLX and some headless EGL implementations cannot export sync files.
        // A completion proof on the live context covers this pass.
        if (!context_live(context, gl)) { return {}; }
        gl.glFinish();
        if (!context_live(context, gl)) { return {}; }
        auto proof = std::make_shared<Fence>(-1);
        proof->status.store(Coverage::covered);
        return proof;
    }
    const auto create = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR"));
    const auto duplicate = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
        eglGetProcAddress("eglDupNativeFenceFDANDROID"));
    const auto destroy = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR"));
    if (!create || !duplicate || !destroy) { return {}; }
    const EGLint attributes[] = {EGL_NONE};
    const auto sync = create(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attributes);
    if (sync == EGL_NO_SYNC_KHR) { return {}; }
    gl.glFlush();
    const bool flushed = gl.glGetError() == GL_NO_ERROR;
    const int fd = flushed ? duplicate(display, sync) : -1;
    const bool destroyed = destroy(display, sync) == EGL_TRUE;
    if (fd < 0 || !destroyed) {
        if (fd >= 0) { close(fd); }
        return {};
    }
    return std::make_shared<Fence>(fd);
}

Coverage poll_fence(const Fence& fence) {
    pollfd fd{fence.fd, POLLIN, 0};
    const auto result = poll(&fd, 1, 0);
    if (result < 0 && errno == EINTR) { return Coverage::pending; }
    if (result < 0 || (fd.revents & (POLLNVAL | POLLERR | POLLHUP))) { return Coverage::failed; }
    if (!result) { return Coverage::pending; }
    sync_file_info info{};
    if (ioctl(fence.fd, SYNC_IOC_FILE_INFO, &info) < 0) {
        return errno == EINTR ? Coverage::pending : Coverage::failed;
    }
    if (info.status < 0) { return Coverage::failed; }
    return info.status > 0 ? Coverage::covered : Coverage::pending;
}

// Fence observations are telemetry only. A queued fence keeps a copy of the
// frame's metadata, never its pixel buffers or a reference to the frame's
// upload, so a stalled telemetry consumer cannot keep frame memory alive (#292).
UploadEvent telemetry_only(UploadEvent event) {
    event.frame.i420 = {};
    if (const auto& upload = event.frame.upload) {
        auto info = std::make_shared<consumer::UploadFrame>();
        info->planes = upload->planes;
        info->matrix = upload->matrix;
        info->range = upload->range;
        info->chroma_cosited_x = upload->chroma_cosited_x;
        info->chroma_cosited_y = upload->chroma_cosited_y;
        info->cpu_copies = upload->cpu_copies;
        info->cpu_copied_bytes = upload->cpu_copied_bytes;
        info->stream_id = upload->stream_id;
        info->submitted_ns = upload->submitted_ns;
        info->decoded_ns = upload->decoded_ns;
        event.frame.upload = std::move(info);
    }
    return event;
}

} // namespace

class UploadScene::Watchdog final {
public:
    explicit Watchdog(UploadScene& scene)
        : scene_(scene), worker_([this](std::stop_token stop) { run(stop); }) {}
    ~Watchdog() {
        {
            const std::lock_guard lock(mutex_);
            worker_.request_stop();
        }
        ready_.notify_one();
        // The worker never calls the observer for observations (only for
        // faults), so this join never waits on telemetry.
        worker_.join();
        // Nobody is left to deliver what is still queued: drop it, counted.
        const std::lock_guard lock(mutex_);
        scene_.lost_observations_->fetch_add(observed_.size());
    }

    bool watch(const std::shared_ptr<Fence>& fence, std::optional<UploadEvent> event) {
        if (fence->status.load() == Coverage::covered) {
            if (event) {
                event->observed_ns = now_ns();
                scene_.emit_event(*event);
            }
            return true;
        }
        if (event) { event = telemetry_only(std::move(*event)); }
        const std::lock_guard lock(mutex_);
        if (entries_.size() == 32) { return false; }
        entries_.push_back({fence, std::move(event)});
        ready_.notify_one();
        return true;
    }

    void expect_frame() {
        const std::lock_guard lock(mutex_);
        if (!pending_since_) { pending_since_ = Clock::now(); }
        ready_.notify_one();
    }

    void frame_progress(bool still_expected) {
        const std::lock_guard lock(mutex_);
        pending_since_ = still_expected ? std::optional{Clock::now()} : std::nullopt;
        ready_.notify_one();
    }

    void swap_progress(bool expected) {
        const std::lock_guard lock(mutex_);
        swap_since_ = expected ? std::optional{Clock::now()} : std::nullopt;
        ready_.notify_one();
    }

    class DriverCall final {
    public:
        explicit DriverCall(Watchdog& watcher) : watcher_(watcher) { progress(); }
        ~DriverCall() { if (!armed_) { watcher_.end_driver_call(); } }
        void progress() { watcher_.begin_driver_call(); }
        void continue_until_pass_finishes() { armed_ = true; }

    private:
        Watchdog& watcher_;
        bool armed_{};
    };

    void begin_driver_call() {
        const std::lock_guard lock(mutex_);
        driver_since_ = Clock::now();
        ready_.notify_one();
    }

    void end_driver_call() {
        const std::lock_guard lock(mutex_);
        driver_since_.reset();
    }

    void begin_teardown() {
        const std::lock_guard lock(mutex_);
        teardown_since_ = Clock::now();
        ready_.notify_one();
    }

    void end_teardown() {
        const std::lock_guard lock(mutex_);
        teardown_since_.reset();
    }

    void confirm_context_finished() {
        const std::lock_guard lock(mutex_);
        for (auto& entry : entries_) {
            entry.fence->status.store(Coverage::covered);
            if (entry.event) { queue_observation(std::move(*entry.event)); }
        }
        entries_.clear();
    }

    // Render thread only (#292): emit queued fence observations, one at a
    // time and with the watchdog mutex released. Each callback runs under its
    // own delivery deadline: after a swap or a context release no other
    // deadline may be armed, so a consumer that wedges here still ends in a
    // render fault. The watchdog thread itself never waits on telemetry.
    void deliver_observations() {
        for (;;) {
            UploadEvent event;
            {
                const std::lock_guard lock(mutex_);
                if (observed_.empty()) { return; }
                event = std::move(observed_.front());
                observed_.pop_front();
                event.observations_lost = std::exchange(unreported_lost_, 0);
                delivery_since_ = Clock::now();
            }
            ready_.notify_one();
            const DeliveryCall delivering(*this);
            scene_.emit_event(event);
        }
    }

private:
    friend struct aa::display::quick_video::UploadSceneTestAccess;

    // Bounds observations awaiting the render thread; more are counted lost.
    static constexpr std::size_t observation_backlog = 32;

    struct Entry {
        std::shared_ptr<Fence> fence;
        std::optional<UploadEvent> event;
    };

    // Disarms the delivery deadline when a callback returns (or throws).
    class DeliveryCall final {
    public:
        explicit DeliveryCall(Watchdog& watcher) : watcher_(watcher) {}
        ~DeliveryCall() {
            const std::lock_guard lock(watcher_.mutex_);
            watcher_.delivery_since_.reset();
        }
        DeliveryCall(const DeliveryCall&) = delete;
        DeliveryCall& operator=(const DeliveryCall&) = delete;

    private:
        Watchdog& watcher_;
    };

    // Caller holds mutex_. Never waits on telemetry.
    void queue_observation(UploadEvent event) {
        if (observed_.size() >= observation_backlog) {
            ++unreported_lost_;
            scene_.lost_observations_->fetch_add(1);
            return;
        }
        event.observed_ns = now_ns();
        observed_.push_back(std::move(event));
    }

    void run(std::stop_token stop) {
        std::unique_lock lock(mutex_);
        const auto expecting_progress = [&] {
            return !entries_.empty() || driver_since_ || pending_since_ || swap_since_ || teardown_since_ ||
                delivery_since_;
        };
        while (!stop.stop_requested()) {
            if (!expecting_progress()) {
                ready_.wait(lock, [&] { return stop.stop_requested() || expecting_progress(); });
            } else {
                ready_.wait_for(lock, 2ms);
            }
            const auto expired = [](const auto& since) { return since && Clock::now() - *since >= 500ms; };
            if (!stop.stop_requested() && (expired(driver_since_) || expired(pending_since_) ||
                                           expired(swap_since_) || expired(teardown_since_) ||
                                           expired(delivery_since_))) {
                const char* reason = expired(driver_since_) ? "opengl_driver_timeout"
                    : expired(teardown_since_) ? "teardown_progress_timeout"
                    : expired(delivery_since_) ? "telemetry_delivery_timeout"
                    : expired(swap_since_) ? "swap_progress_timeout" : "render_progress_timeout";
                teardown_since_.reset();
                delivery_since_.reset();
                swap_since_.reset();
                driver_since_.reset();
                pending_since_.reset();
                lock.unlock();
                scene_.fault(reason);
                lock.lock();
            }
            const char* fence_fault = nullptr;
            for (auto it = entries_.begin(); it != entries_.end();) {
                const auto& fence = it->fence;
                // A fence already marked covered needs no poll (test seam, #292).
                const auto status = fence->status.load() == Coverage::covered ? Coverage::covered
                                                                               : poll_fence(*fence);
                if (status == Coverage::pending && Clock::now() - fence->inserted < 500ms &&
                    !stop.stop_requested()) {
                    ++it;
                    continue;
                }
                if (status != Coverage::covered) {
                    fence->status.store(Coverage::failed);
                    if (!stop.stop_requested() && !fence_fault) {
                        fence_fault = status == Coverage::pending ? "fence_timeout" : "fence_error";
                    }
                } else {
                    fence->status.store(Coverage::covered);
                    if (it->event) { queue_observation(std::move(*it->event)); }
                }
                it = entries_.erase(it);
            }
            if (fence_fault) {
                lock.unlock();
                scene_.fault(fence_fault);
                lock.lock();
            }
        }
    }

    UploadScene& scene_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::vector<Entry> entries_;
    std::deque<UploadEvent> observed_;
    std::uint64_t unreported_lost_{};
    std::optional<Clock::time_point> driver_since_;
    std::optional<Clock::time_point> pending_since_;
    std::optional<Clock::time_point> swap_since_;
    std::optional<Clock::time_point> teardown_since_;
    std::optional<Clock::time_point> delivery_since_;
    std::jthread worker_;
};

std::function<void()> UploadSceneTestAccess::watch_pending_fence(UploadScene& scene, UploadEvent event) {
    auto fence = std::make_shared<Fence>(-1);
    if (!scene.watchdog_->watch(fence, std::move(event))) { return {}; }
    return [fence] { fence->status.store(Coverage::covered); };
}

void UploadSceneTestAccess::confirm_context_finished(UploadScene& scene) {
    scene.watchdog_->confirm_context_finished();
}

void UploadSceneTestAccess::deliver_observations(UploadScene& scene) {
    scene.watchdog_->deliver_observations();
}

std::size_t UploadSceneTestAccess::pending_fences(UploadScene& scene) {
    const std::lock_guard lock(scene.watchdog_->mutex_);
    return scene.watchdog_->entries_.size();
}

std::uint64_t UploadSceneTestAccess::delivery_started_ns(const UploadScene& scene) {
    const std::lock_guard lock(scene.watchdog_->mutex_);
    const auto started = scene.watchdog_->delivery_since_;
    if (!started) { return 0; }
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        started->time_since_epoch()).count());
}

void UploadSceneTestAccess::set_clock(UploadScene& scene, std::function<std::uint64_t()> clock) {
    scene.clock_ = std::move(clock);
}

std::uint64_t UploadSceneTestAccess::frames_expected(const UploadScene& scene) {
    return scene.frames_expected_;
}

void UploadSceneTestAccess::acknowledge_progress(UploadScene& scene) {
    scene.draw_started(true);
}

namespace {

constexpr auto vertex_shader = R"(
in vec2 corner;
uniform mat4 transform;
uniform vec2 origin;
uniform vec2 size;
uniform vec2 uv_origin;
uniform vec2 uv_size;
out vec2 uv;
void main() {
    uv = uv_origin + corner * uv_size;
    gl_Position = transform * vec4(origin + corner * size, 0.0, 1.0);
}
)";

constexpr auto fragment_shader = R"(
in vec2 uv;
out vec4 frag;
uniform sampler2D y_plane;
uniform sampler2D u_plane;
uniform sampler2D v_plane;
uniform vec2 chroma_shift;
uniform vec2 luma_min;
uniform vec2 luma_max;
uniform vec2 chroma_min;
uniform vec2 chroma_max;
uniform vec3 offset;
uniform vec3 red;
uniform vec3 green;
uniform vec3 blue;
uniform float opacity;
void main() {
    vec2 luma_uv = clamp(uv, luma_min, luma_max);
    vec2 chroma_uv = clamp(uv + chroma_shift, chroma_min, chroma_max);
    vec3 yuv = vec3(texture(y_plane, luma_uv).r, texture(u_plane, chroma_uv).r,
                    texture(v_plane, chroma_uv).r) - offset;
    vec3 rgb = clamp(vec3(dot(red, yuv), dot(green, yuv), dot(blue, yuv)), 0.0, 1.0);
    frag = vec4(rgb * opacity, opacity);
}
)";

bool valid_plane(consumer::UploadPlane plane, std::size_t size, std::size_t width, std::size_t height) {
    return width > 0 && height > 0 && plane.stride >= width &&
        plane.stride <= static_cast<std::size_t>(std::numeric_limits<GLint>::max()) &&
        plane.offset <= size && width <= size - plane.offset &&
        height - 1 <= (size - plane.offset - width) / plane.stride;
}

QVector3D vec3(const std::array<float, 3>& value) {
    return {value[0], value[1], value[2]};
}

} // namespace

UploadScene::UploadScene(UploadObserver observer)
    : observer_(std::move(observer)), watchdog_(std::make_unique<Watchdog>(*this)) {}

UploadScene::~UploadScene() = default;

UploadScene::Teardown::Teardown(std::shared_ptr<UploadScene> scene) : scene_(std::move(scene)) {
    if (scene_) { scene_->watchdog_->begin_teardown(); }
}

UploadScene::Teardown::~Teardown() {
    if (scene_) { scene_->watchdog_->end_teardown(); }
}

void UploadScene::fault(const char* reason) {
    if (!faulted_.exchange(true)) {
        emit_event({UploadEvent::Stage::fault, {}, 0, now_ns(), 0, reason});
    }
}

void UploadScene::draw_started(bool consuming) {
    if (!consuming) { return; }
    const std::lock_guard lock(mutex_);
    watchdog_->frame_progress(pending_.has_value());
}

void UploadScene::expect_swap() {
    const std::lock_guard lock(mutex_);
    if (visible_) { watchdog_->swap_progress(true); }
}

std::uint64_t UploadScene::pacing_now() const {
    return clock_ ? clock_() : now_ns();
}

void UploadScene::emit_event(const UploadEvent& event) const {
    if (observer_) { observer_(event); }
}

std::uint64_t UploadScene::publish(const consumer::DecodedFrame& frame) {
    if (!frame.upload) { return 0; }
    // #290: tokens and pacing-only times only while a pacing log is set.
    const bool pacing = pacing_.load(std::memory_order_relaxed);
    std::optional<consumer::DecodedFrame> superseded;
    std::uint64_t superseded_publication = 0;
    std::uint64_t superseded_ns = 0;
    std::uint64_t publication = 0;
    bool hidden = false;
    bool faulted = false;
    {
        const std::lock_guard lock(mutex_);
        if (pacing) { publication = ++next_publication_; }
        faulted = faulted_.load();
        if (visible_ && !faulted) {
            superseded = std::exchange(pending_, frame);
            // The replacement time is the mailbox exchange itself, not after
            // the watchdog call and the unlock.
            if (pacing) {
                if (superseded) { superseded_ns = pacing_now(); }
                ++frames_expected_; // test checkpoint, pacing only
            }
            superseded_publication = std::exchange(pending_publication_, publication);
            watchdog_->expect_frame();
        } else {
            hidden = true;
        }
    }
    if (superseded) {
        UploadEvent event{UploadEvent::Stage::superseded, *superseded, 0, superseded_ns};
        if (pacing) {
            event.publication = superseded_publication;
            event.by_publication = publication;
            event.by_frame = frame.frame;
            event.by_timestamp_ns = frame.timestamp_ns;
        }
        emit_event(event);
    }
    if (faulted) {
        UploadEvent event{UploadEvent::Stage::failed, frame, 0, now_ns(), 0, "renderer_faulted"};
        event.publication = publication;
        emit_event(event);
    } else if (hidden) {
        UploadEvent event{UploadEvent::Stage::hidden, frame, 0, pacing ? pacing_now() : 0};
        event.publication = publication;
        emit_event(event);
    }
    return publication;
}

void UploadScene::set_visible(bool visible) {
    std::optional<consumer::DecodedFrame> hidden;
    std::uint64_t publication = 0;
    {
        const std::lock_guard lock(mutex_);
        if (visible_ == visible) { return; }
        visible_ = visible;
        if (!visible) {
            watchdog_->frame_progress(false);
            watchdog_->swap_progress(false);
            detach_ = true;
            hidden = std::exchange(pending_, {});
            publication = std::exchange(pending_publication_, 0);
        }
    }
    if (hidden) {
        UploadEvent event{UploadEvent::Stage::hidden, *hidden, 0, pacing() ? pacing_now() : 0};
        event.publication = publication;
        emit_event(event);
    }
}

void UploadScene::clear() {
    std::optional<consumer::DecodedFrame> dropped;
    std::uint64_t publication = 0;
    {
        const std::lock_guard lock(mutex_);
        watchdog_->frame_progress(false);
        detach_ = true;
        dropped = std::exchange(pending_, {});
        publication = std::exchange(pending_publication_, 0);
    }
    if (dropped) {
        UploadEvent event{UploadEvent::Stage::dropped, *dropped, 0, pacing() ? pacing_now() : 0, 0, "stream_ended"};
        event.publication = publication;
        emit_event(event);
    }
}

UploadScene::Pending UploadScene::take() {
    const std::lock_guard lock(mutex_);
    auto frame = std::exchange(pending_, {});
    if (frame) { watchdog_->frame_progress(true); }
    return {std::move(frame), std::exchange(detach_, false), !visible_, std::exchange(pending_publication_, 0)};
}

namespace {
// #282: the publication that replaced a `superseded` one.
struct Replacement final {
    std::uint64_t publication{};
    std::uint64_t frame{};
    std::uint64_t timestamp_ns{};
};
} // namespace

class UploadNode::Renderer final {
public:
    explicit Renderer(std::shared_ptr<UploadScene> scene)
        : scene_(std::move(scene)), watcher_(*scene_->watchdog_) {}

    void sync() {
        auto next = scene_->take();
        hidden_ = next.hidden;
        if (next.detach) {
            discard_pending(hidden_ ? UploadEvent::Stage::hidden : UploadEvent::Stage::dropped);
            retire_current(hidden_ ? UploadEvent::Stage::hidden : UploadEvent::Stage::dropped);
        }
        if (next.frame) {
            discard_pending(UploadEvent::Stage::superseded, nullptr,
                            Replacement{next.publication, next.frame->frame, next.frame->timestamp_ns});
            pending_ = std::move(next.frame);
            pending_publication_ = next.publication;
        }
    }

    void draw(const UploadNode& node, const QSGRenderNode::RenderState& state,
              const QMatrix4x4& model, QSize viewport) {
        if (hidden_ || (!pending_ && !current_) || scene_->faulted() ||
            node.inheritedOpacity() <= 0.0F || node.rect().isEmpty() ||
            (state.scissorEnabled() && state.scissorRect().isEmpty())) { return; }
        UploadScene::Watchdog::DriverCall watched(watcher_);
        scene_->draw_started(pending_.has_value());
        auto* context = QOpenGLContext::currentContext();
        if (!context || (context_ && context_ != context)) {
            fault("opengl_context_unavailable");
            return;
        }
        auto& gl = *context->extraFunctions();
        if (!program_ && !initialize(context, gl, watched)) {
            fault("opengl_upload_initialization_failed");
            return;
        }
        if (scene_->faulted()) { return; }
        if (pending_) {
            auto available = std::find_if(slots_.begin(), slots_.end(), [&](const Slot& slot) {
                return &slot != current_ && reusable(slot);
            });
            if (available == slots_.end()) {
                discard_pending(UploadEvent::Stage::dropped, "credits_exhausted");
            } else {
                retire_current(UploadEvent::Stage::superseded,
                               Replacement{pending_publication_, pending_->frame, pending_->timestamp_ns});
                current_ = &*available;
                current_->event = {};
                current_->queued = false;
                current_->event.frame = std::move(*pending_);
                current_->event.publication = std::exchange(pending_publication_, 0);
                pending_.reset();
                current_->latest = {};
                current_->latest.begin();
                used_ = current_;
                if (!upload(gl, *current_, watched)) {
                    fault("gl_upload_failed");
                    return;
                }
            }
        }
        if (!current_ || scene_->faulted()) { return; }
        auto& slot = *current_;
        slot.latest.begin();
        used_ = &slot;

        // In Qt Quick's OpenGL RHI, no preceding scene batch is required to
        // have set the viewport when this node is the first draw of the pass.
        gl.glViewport(0, 0, viewport.width(), viewport.height());
        const auto scissor = state.scissorRect();
        if (state.scissorEnabled()) {
            gl.glEnable(GL_SCISSOR_TEST);
            gl.glScissor(scissor.x(), scissor.y(), scissor.width(), scissor.height());
        } else {
            gl.glDisable(GL_SCISSOR_TEST);
        }
        if (state.stencilEnabled()) {
            gl.glEnable(GL_STENCIL_TEST);
            gl.glStencilFunc(GL_EQUAL, state.stencilValue(), ~0U);
            gl.glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        } else {
            gl.glDisable(GL_STENCIL_TEST);
        }
        gl.glDisable(GL_DEPTH_TEST);
        gl.glDisable(GL_CULL_FACE);
        gl.glEnable(GL_BLEND);
        gl.glBlendEquation(GL_FUNC_ADD);
        gl.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        if (!program_->bind()) {
            fault("gl_shader_bind_failed");
            return;
        }
        gl.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl.glDepthMask(GL_FALSE);
        const auto rect = node.rect();
        const auto& frame = slot.event.frame;
        const auto& pixels = *frame.upload;
        const auto conversion = upload_transform(pixels.matrix, pixels.range, frame.height);
        program_->setUniformValue("transform", *state.projectionMatrix() * model);
        program_->setUniformValue("origin", QVector2D(static_cast<float>(rect.x()), static_cast<float>(rect.y())));
        program_->setUniformValue("size", QVector2D(static_cast<float>(rect.width()), static_cast<float>(rect.height())));
        program_->setUniformValue("opacity", static_cast<float>(node.inheritedOpacity()));
        const auto crop = node.crop();
        program_->setUniformValue("uv_origin", QVector2D(static_cast<float>(crop.x()), static_cast<float>(crop.y())));
        program_->setUniformValue("uv_size", QVector2D(static_cast<float>(crop.width()), static_cast<float>(crop.height())));
        const auto luma_x = crop_clamp(crop.x(), crop.width(), frame.width);
        const auto luma_y = crop_clamp(crop.y(), crop.height(), frame.height);
        const auto chroma_x = crop_clamp(crop.x(), crop.width(), (frame.width + 1) / 2);
        const auto chroma_y = crop_clamp(crop.y(), crop.height(), (frame.height + 1) / 2);
        program_->setUniformValue("luma_min", QVector2D(luma_x.min, luma_y.min));
        program_->setUniformValue("luma_max", QVector2D(luma_x.max, luma_y.max));
        program_->setUniformValue("chroma_min", QVector2D(chroma_x.min, chroma_y.min));
        program_->setUniformValue("chroma_max", QVector2D(chroma_x.max, chroma_y.max));
        program_->setUniformValue("chroma_shift", QVector2D(
            pixels.chroma_cosited_x ? 0.5F / frame.width : 0.0F,
            pixels.chroma_cosited_y ? 0.5F / frame.height : 0.0F));
        program_->setUniformValue("offset", vec3(conversion.offset));
        program_->setUniformValue("red", vec3(conversion.red));
        program_->setUniformValue("green", vec3(conversion.green));
        program_->setUniformValue("blue", vec3(conversion.blue));
        program_->setUniformValue("y_plane", 0);
        program_->setUniformValue("u_plane", 1);
        program_->setUniformValue("v_plane", 2);
        for (unsigned i = 0; i < slot.textures.size(); ++i) {
            gl.glActiveTexture(GL_TEXTURE0 + i);
            gl.glBindTexture(GL_TEXTURE_2D, slot.textures[i]);
        }
        gl.glBindVertexArray(vao_);
        watched.progress();
        gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        watched.progress();
        gl.glBindVertexArray(0);
        for (unsigned i = 0; i < slot.textures.size(); ++i) {
            gl.glActiveTexture(GL_TEXTURE0 + i);
            gl.glBindTexture(GL_TEXTURE_2D, 0);
        }
        gl.glActiveTexture(GL_TEXTURE0);
        program_->release();
        if (gl.glGetError() != GL_NO_ERROR) {
            fault("gl_draw_failed");
        } else if (!scene_->faulted()) {
            watched.continue_until_pass_finishes();
            draw_succeeded_ = true;
            if (!slot.event.drawn_ns) {
                slot.event.drawn_ns = now_ns();
                first_draw_ = true;
            }
        }
    }

    void finish_pass() {
        if (pending_) {
            // Qt completed the pass without drawing this node, for example
            // because an ancestor made it transparent after publication.
            scene_->draw_started(true);
            discard_pending(UploadEvent::Stage::hidden);
        }
        awaiting_swap_ = nullptr;
        const bool draw_succeeded = std::exchange(draw_succeeded_, false);
        auto* slot = std::exchange(used_, nullptr);
        if (!slot) { return; }
        const bool first_draw = std::exchange(first_draw_, false);
        auto* context = QOpenGLContext::currentContext();
        if (!context || context != context_) {
            fault("opengl_context_lost");
            return;
        }
        const UploadScene::Watchdog::DriverCall watched(watcher_);
        auto fence = fence_after_pass(context, *context->extraFunctions());
        std::optional<UploadEvent> observation;
        if (first_draw) {
            observation = slot->event;
            observation->stage = UploadEvent::Stage::fence_seen;
        }
        if (!fence || !watcher_.watch(fence, std::move(observation))) {
            fault("fence_unavailable");
            return;
        }
        slot->latest.cover(std::move(fence));
        if (draw_succeeded && !scene_->faulted()) {
            scene_->expect_swap();
            if (!slot->queued) { awaiting_swap_ = slot; }
        }
    }

    void swapped() {
        watcher_.swap_progress(false);
        auto* slot = std::exchange(awaiting_swap_, nullptr);
        if (slot && !scene_->faulted()) {
            slot->queued = true;
            auto event = slot->event;
            event.stage = UploadEvent::Stage::queued;
            event.observed_ns = now_ns();
            scene_->emit_event(event);
        }
        watcher_.deliver_observations();
    }

    void release() {
        watcher_.swap_progress(false);
        discard_pending(UploadEvent::Stage::dropped, "scene_invalidated");
        retire_current(UploadEvent::Stage::dropped);
        // Shader/program destruction can call GL even after the explicit
        // texture deletes. Keep that work covered during scene invalidation too.
        std::optional<UploadScene::Watchdog::DriverCall> watched;
        if (context_ || program_) { watched.emplace(watcher_); }
        auto* context = QOpenGLContext::currentContext();
        bool finished = false;
        if (context_ && context == context_) {
            auto& gl = *context->extraFunctions();
            if (context_live(context, gl)) {
                gl.glFinish();
                finished = context_live(context, gl);
            }
            if (finished) {
                watcher_.confirm_context_finished();
                for (const auto& slot : slots_) {
                    gl.glDeleteTextures(static_cast<GLsizei>(slot.textures.size()), slot.textures.data());
                }
                gl.glDeleteVertexArrays(1, &vao_);
                gl.glDeleteBuffers(1, &vbo_);
            }
        }
        if (context_ && !finished) {
            fault("opengl_context_lost");
            for (const auto& slot : slots_) {
                if (!reusable(slot)) {
                    auto event = slot.event;
                    event.stage = UploadEvent::Stage::quarantined;
                    event.reason = "lease_dropped_unfenced";
                    scene_->emit_event(event);
                }
            }
        }
        context_ = nullptr;
        program_.reset();
        slots_ = {};
        used_ = nullptr;
        first_draw_ = false;
        draw_succeeded_ = false;
        watched.reset();
        watcher_.deliver_observations();
    }

private:
    struct Slot {
        std::array<GLuint, 3> textures{};
        LatestUse<std::shared_ptr<Fence>> latest;
        UploadEvent event;
        bool queued{};
    };

    static bool reusable(const Slot& slot) {
        return slot.latest.reusable([](const auto& proof) {
            return proof->status.load() == Coverage::covered;
        });
    }

    static void replaced_by(UploadEvent& event, const Replacement& by) {
        event.by_publication = by.publication;
        event.by_frame = by.frame;
        event.by_timestamp_ns = by.timestamp_ns;
    }

    // #290: disposition time and replacement are pacing-only: filled for a
    // publication with a pacing token while pacing is on.
    [[nodiscard]] bool paced(const UploadEvent& event) const {
        return event.publication != 0 && scene_->pacing();
    }

    void discard_pending(UploadEvent::Stage stage, const char* reason = nullptr, Replacement by = {}) {
        if (pending_) {
            UploadEvent event{stage, *pending_, 0, 0, 0, reason};
            event.publication = std::exchange(pending_publication_, 0);
            if (paced(event)) {
                event.observed_ns = scene_->pacing_now();
                replaced_by(event, by);
            }
            scene_->emit_event(event);
            pending_.reset();
        }
    }

    void retire_current(UploadEvent::Stage stage, Replacement by = {}) {
        if (current_ && !current_->queued) {
            auto event = current_->event;
            event.stage = stage;
            if (paced(event)) {
                event.observed_ns = scene_->pacing_now();
                replaced_by(event, by);
            }
            scene_->emit_event(event);
        }
        current_ = nullptr;
        awaiting_swap_ = nullptr;
    }

    void fault(const char* reason) {
        if (std::exchange(failed_, true)) { return; }
        // Notify the exit handler before frame disposition telemetry can block.
        scene_->fault(reason);
        if (current_ && !current_->queued) {
            auto event = current_->event;
            event.stage = UploadEvent::Stage::failed;
            event.reason = reason;
            scene_->emit_event(event);
            current_->queued = true; // Terminal disposition already emitted.
        }
        discard_pending(UploadEvent::Stage::failed, reason);
    }

    bool initialize(QOpenGLContext* context, QOpenGLExtraFunctions& gl,
                    UploadScene::Watchdog::DriverCall& watched) {
        if (context->format().majorVersion() < 3) { return false; }
        context_ = context;
        program_ = std::make_unique<QOpenGLShaderProgram>();
        const QByteArray version = context->isOpenGLES() ? "#version 300 es\nprecision highp float;\n" : "#version 130\n";
        if (!program_->addShaderFromSourceCode(QOpenGLShader::Vertex, version + vertex_shader)) { return false; }
        watched.progress();
        if (scene_->faulted() || !program_->addShaderFromSourceCode(QOpenGLShader::Fragment, version + fragment_shader)) {
            return false;
        }
        watched.progress();
        program_->bindAttributeLocation("corner", 0);
        if (scene_->faulted() || !program_->link()) { return false; }
        watched.progress();
        constexpr std::array<GLfloat, 8> corners{0, 0, 1, 0, 0, 1, 1, 1};
        gl.glGenVertexArrays(1, &vao_);
        gl.glBindVertexArray(vao_);
        gl.glGenBuffers(1, &vbo_);
        gl.glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        gl.glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners.data(), GL_STATIC_DRAW);
        gl.glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        gl.glEnableVertexAttribArray(0);
        gl.glBindVertexArray(0);
        gl.glBindBuffer(GL_ARRAY_BUFFER, 0);
        return gl.glGetError() == GL_NO_ERROR;
    }

    bool upload(QOpenGLExtraFunctions& gl, Slot& slot, UploadScene::Watchdog::DriverCall& watched) {
        auto& event = slot.event;
        const auto& frame = event.frame;
        const auto& pixels = *frame.upload;
        if ((frame.width % 2) || (frame.height % 2)) { return false; }
        for (unsigned i = 0; i < pixels.planes.size(); ++i) {
            const auto scale = i ? 2 : 1;
            if (!valid_plane(pixels.planes[i], pixels.bytes.size(),
                             static_cast<std::size_t>(frame.width / scale),
                             static_cast<std::size_t>(frame.height / scale))) {
                return false;
            }
        }
        if (slot.textures.front() == 0) {
            gl.glGenTextures(static_cast<GLsizei>(slot.textures.size()), slot.textures.data());
        }
        GLint alignment{}, row_length{}, skip_rows{}, skip_pixels{}, pbo{};
        gl.glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        gl.glGetIntegerv(GL_UNPACK_ROW_LENGTH, &row_length);
        gl.glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skip_rows);
        gl.glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skip_pixels);
        gl.glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &pbo);
        gl.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        gl.glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        gl.glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        gl.glActiveTexture(GL_TEXTURE0);
        bool success = true;
        for (unsigned i = 0; i < slot.textures.size(); ++i) {
            const auto scale = i ? 2 : 1;
            gl.glBindTexture(GL_TEXTURE_2D, slot.textures[i]);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(pixels.planes[i].stride));
            watched.progress();
            gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, frame.width / scale, frame.height / scale,
                            0, GL_RED, GL_UNSIGNED_BYTE, pixels.bytes.data() + pixels.planes[i].offset);
            ++event.gl_uploads;
            if (gl.glGetError() != GL_NO_ERROR || scene_->faulted()) {
                success = false;
                break;
            }
        }
        gl.glBindTexture(GL_TEXTURE_2D, 0);
        gl.glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
        gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, row_length);
        gl.glPixelStorei(GL_UNPACK_SKIP_ROWS, skip_rows);
        gl.glPixelStorei(GL_UNPACK_SKIP_PIXELS, skip_pixels);
        gl.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(pbo));
        return success;
    }

    const std::shared_ptr<UploadScene> scene_;
    UploadScene::Watchdog& watcher_;
    std::array<Slot, 3> slots_{};
    std::optional<consumer::DecodedFrame> pending_;
    std::uint64_t pending_publication_{};
    Slot* current_{};
    Slot* used_{};
    Slot* awaiting_swap_{};
    QOpenGLContext* context_{};
    std::unique_ptr<QOpenGLShaderProgram> program_;
    GLuint vao_{};
    GLuint vbo_{};
    bool first_draw_{};
    bool draw_succeeded_{};
    bool hidden_{};
    bool failed_{};
};

UploadNode::UploadNode(QQuickWindow* window, std::shared_ptr<UploadScene> scene)
    : window_(window), scene_(std::move(scene)), renderer_(std::make_unique<Renderer>(scene_)) {
    after_rendering_ = QObject::connect(window, &QQuickWindow::afterRendering, window,
        [this] { renderer_->finish_pass(); }, Qt::DirectConnection);
    swapped_ = QObject::connect(window, &QQuickWindow::frameSwapped, window,
        [this] { renderer_->swapped(); }, Qt::DirectConnection);
    invalidated_ = QObject::connect(window, &QQuickWindow::sceneGraphInvalidated, window,
        [this] { releaseResources(); }, Qt::DirectConnection);
}

UploadNode::~UploadNode() {
    QObject::disconnect(after_rendering_);
    QObject::disconnect(swapped_);
    QObject::disconnect(invalidated_);
    releaseResources();
}

void UploadNode::sync(QRectF rect, QRectF crop) {
    rect_ = rect;
    crop_ = crop;
    renderer_->sync();
    markDirty(DirtyGeometry | DirtyMaterial);
}

void UploadNode::prepare() {
    // Qt 6.4.2's RHI stores the model matrix in a stack local during prepare().
    // Take the value while that storage is still valid.
    model_ = matrix() ? *matrix() : QMatrix4x4{};
}

void UploadNode::render(const RenderState* state) {
    renderer_->draw(*this, *state, model_, window_->size() * window_->effectiveDevicePixelRatio());
}
void UploadNode::releaseResources() { renderer_->release(); }
QRectF UploadNode::rect() const { return rect_; }
QSGRenderNode::RenderingFlags UploadNode::flags() const { return BoundedRectRendering; }
QSGRenderNode::StateFlags UploadNode::changedStates() const {
    return DepthState | StencilState | ScissorState | ColorState | BlendState | CullState | ViewportState;
}

} // namespace aa::display::quick_video
