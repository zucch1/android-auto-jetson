// SPDX-License-Identifier: GPL-3.0-or-later
#include "ZeroCopyNode.hpp"
#include "UploadNode.hpp"

#include "DmabufImport.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <QByteArray>
#include <QOpenGLContext>
#include <QOpenGLContextGroup>
#include <QOpenGLExtraFunctions>
#include <QPointer>
#include <QOpenGLShaderProgram>
#include <QQuickWindow>
#include <QVector2D>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <unistd.h>
#include <utility>
#include <vector>

namespace aa::display::quick_video {

namespace {
// gpu_import::kExternalFragmentShader with the sample clamped to the crop.
constexpr const char* kCroppedExternalFragmentShader =
    "#extension GL_OES_EGL_image_external : require\n"
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "uniform samplerExternalOES picture;\n"
    "uniform float opacity;\n"
    "uniform vec2 uv_min;\n"
    "uniform vec2 uv_max;\n"
    "varying vec2 uv;\n"
    "void main() { gl_FragColor = vec4(texture2D(picture, clamp(uv, uv_min, uv_max)).rgb * opacity, opacity); }\n";
} // namespace

namespace {

constexpr unsigned kTextureExternal = gpu_import::kTextureExternalOes;
std::atomic<consumer::gpu::GraphicsContextId> g_context_ids{1ULL << 61U};

// §4 "No proof without a live context": current, valid, no error and, where
// the context can report one, no reset.
bool context_live(QOpenGLContext* context, QOpenGLExtraFunctions& gl) {
    if (!context || QOpenGLContext::currentContext() != context || !context->isValid()
        || gl.glGetError() != GL_NO_ERROR) {
        return false;
    }
    const bool robustness = context->hasExtension("GL_KHR_robustness") || context->hasExtension("GL_EXT_robustness");
    if (!robustness && context->format().version() < std::pair{3, 2}) {
        return true;
    }
    using ResetStatus = GLenum (*)();
    auto reset = reinterpret_cast<ResetStatus>(context->getProcAddress("glGetGraphicsResetStatus"));
    if (!reset) {
        reset = reinterpret_cast<ResetStatus>(context->getProcAddress("glGetGraphicsResetStatusKHR"));
    }
    if (!reset) {
        reset = reinterpret_cast<ResetStatus>(context->getProcAddress("glGetGraphicsResetStatusEXT"));
    }
    return reset && reset() == GL_NO_ERROR && gl.glGetError() == GL_NO_ERROR;
}

} // namespace

class ZeroCopyScene::Gl final : public gpu_import::PresenterGl {
public:
    // Binds to the current context; false: it cannot import.
    bool bind(std::string& error) {
        auto* current = QOpenGLContext::currentContext();
        if (!current) {
            error = "no_current_context";
            return false;
        }
        if (current == context_) {
            return true;
        }
        if (!current->isOpenGLES()) {
            error = "gles_context_required"; // samplerExternalOES
            return false;
        }
        std::string detail;
        auto importer = gpu_import::DmabufImporter::load(eglGetCurrentDisplay(), detail);
        if (!importer) {
            error = "egl_dmabuf_unavailable";
            return false;
        }
        const char* extensions = eglQueryString(importer->display(), EGL_EXTENSIONS);
        native_fences_ = extensions && QByteArray(extensions).split(' ').contains("EGL_ANDROID_native_fence_sync");
        importer_.emplace(*importer);
        program_.reset();
        context_ = current;
        group_ = group_of(current->shareGroup());
        id_ = g_context_ids.fetch_add(1) + 1;
        return true;
    }

    consumer::gpu::GraphicsContextId context() override {
        std::string error;
        return bind(error) ? id_ : 0;
    }

    std::optional<gpu_import::Import> import(const consumer::gpu::GpuFrame& frame) override {
        auto& gl = functions();
        std::string error;
        const EGLImageKHR image = importer_->create(frame, error);
        if (image == EGL_NO_IMAGE_KHR) {
            return std::nullopt;
        }
        GLuint texture = 0;
        gl.glGenTextures(1, &texture);
        gl.glBindTexture(kTextureExternal, texture);
        gl.glTexParameteri(kTextureExternal, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl.glTexParameteri(kTextureExternal, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl.glTexParameteri(kTextureExternal, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.glTexParameteri(kTextureExternal, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        importer_->target_external(image);
        const bool ok = gl.glGetError() == GL_NO_ERROR;
        gl.glBindTexture(kTextureExternal, 0);
        if (!ok) {
            gl.glDeleteTextures(1, &texture);
            importer_->destroy(image);
            return std::nullopt;
        }
        return gpu_import::Import{reinterpret_cast<std::uintptr_t>(image), texture,
                                  reinterpret_cast<std::uintptr_t>(importer_->display()), group_};
    }

    bool rebind(const gpu_import::Import& import) override {
        auto& gl = functions();
        gl.glBindTexture(kTextureExternal, import.texture);
        importer_->target_external(reinterpret_cast<EGLImageKHR>(import.image));
        const bool ok = gl.glGetError() == GL_NO_ERROR;
        gl.glBindTexture(kTextureExternal, 0);
        return ok;
    }

    bool native_fences() override { return native_fences_; }

    std::optional<consumer::gpu::SyncFd> fence() override {
        const auto create = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR"));
        const auto duplicate = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
            eglGetProcAddress("eglDupNativeFenceFDANDROID"));
        const auto destroy = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR"));
        if (!create || !duplicate || !destroy) {
            return std::nullopt;
        }
        const EGLDisplay display = importer_->display();
        const EGLint attributes[] = {EGL_NONE};
        const EGLSyncKHR sync = create(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attributes);
        if (sync == EGL_NO_SYNC_KHR) {
            return std::nullopt;
        }
        auto& gl = functions();
        gl.glFlush();
        const bool flushed = gl.glGetError() == GL_NO_ERROR;
        const int fd = flushed ? duplicate(display, sync) : -1;
        const bool destroyed = destroy(display, sync) == EGL_TRUE;
        if (fd >= 0 && !destroyed) {
            ::close(fd);
            return std::nullopt;
        }
        return consumer::gpu::SyncFd::adopt(fd);
    }

    consumer::gpu::ContextFinishWitness finish() override {
        consumer::gpu::ContextFinishWitness witness;
        auto* current = QOpenGLContext::currentContext();
        if (!current || current != context_) {
            return witness;
        }
        auto& gl = functions();
        witness.context = id_;
        witness.context_current = true;
        if (!context_live(current, gl)) {
            return witness;
        }
        gl.glFinish();
        witness.context_live = context_live(current, gl);
        witness.finish_returned_without_error = witness.context_live;
        return witness;
    }

    bool owns(const gpu_import::Import& import) override {
        auto* current = QOpenGLContext::currentContext();
        return current && group_of(current->shareGroup()) == import.share_group;
    }

    bool share_group_alive(const gpu_import::Import& import) override {
        for (const auto& [id, group] : groups_) {
            if (id == import.share_group) {
                return !group.isNull();
            }
        }
        return false;
    }

    void delete_texture(const gpu_import::Import& import) override {
        const GLuint texture = import.texture;
        QOpenGLContext::currentContext()->extraFunctions()->glDeleteTextures(1, &texture);
    }

    bool destroy_image(const gpu_import::Import& import) override {
        const auto destroy = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
        return destroy
            && destroy(reinterpret_cast<EGLDisplay>(import.display), reinterpret_cast<EGLImageKHR>(import.image))
                == EGL_TRUE;
    }

    QOpenGLExtraFunctions& functions() { return *context_->extraFunctions(); }

    QOpenGLShaderProgram* program() {
        if (!program_) {
            auto program = std::make_unique<QOpenGLShaderProgram>();
            if (!program->addShaderFromSourceCode(QOpenGLShader::Vertex, gpu_import::kExternalVertexShader)
                || !program->addShaderFromSourceCode(QOpenGLShader::Fragment, kCroppedExternalFragmentShader)) {
                return nullptr;
            }
            program->bindAttributeLocation("position", 0);
            program->bindAttributeLocation("texture_coordinate", 1);
            if (!program->link()) {
                return nullptr;
            }
            program_ = std::move(program);
        }
        return program_.get();
    }

    void forget() {
        program_.reset();
        importer_.reset();
        context_ = nullptr;
    }

private:
    // A share group keeps its id while Qt keeps the group object: the
    // pointer of a destroyed one is never mistaken for it.
    std::uint64_t group_of(QOpenGLContextGroup* group) {
        for (const auto& [id, known] : groups_) {
            if (!known.isNull() && known.data() == group) {
                return id;
            }
        }
        groups_.emplace_back(groups_.size() + 1, group);
        return groups_.back().first;
    }

    QOpenGLContext* context_{};
    std::vector<std::pair<std::uint64_t, QPointer<QOpenGLContextGroup>>> groups_;
    std::uint64_t group_{};
    consumer::gpu::GraphicsContextId id_{};
    std::optional<gpu_import::DmabufImporter> importer_;
    std::unique_ptr<QOpenGLShaderProgram> program_;
    bool native_fences_{};
};

std::shared_ptr<ZeroCopyScene> ZeroCopyScene::create(gpu_import::ZeroCopyPresenter::Observer observer,
                                                     ZeroCopyFault fault) {
    return std::shared_ptr<ZeroCopyScene>(new ZeroCopyScene(std::move(observer), std::move(fault)));
}

ZeroCopyScene::ZeroCopyScene(gpu_import::ZeroCopyPresenter::Observer observer, ZeroCopyFault fault)
    : fault_(std::move(fault)), presenter_(std::move(observer), [this] { wake(); }),
      gl_(std::make_unique<Gl>()), watchdog_([this](const std::string&) { this->fault("opengl_driver_timeout"); }),
      frame_watchdog_([this](const std::string&) { this->fault("swap_progress_timeout"); }),
      teardown_watchdog_([this](const std::string&) { this->fault("teardown_progress_timeout"); }) {}

ZeroCopyScene::Teardown::Teardown(std::shared_ptr<ZeroCopyScene> scene)
    : scene_(std::move(scene)),
      watched_(std::make_unique<consumer::gpu::CallWatchdog::Scope>(scene_->teardown_watchdog_,
                                                                     "zero_copy_teardown")) {}

ZeroCopyScene::Teardown::~Teardown() {
    watched_.reset();
    // Past its limit the fault handler has returned before the caller goes on,
    // also when the watchdog thread had not got to it yet.
    if (scene_->teardown_watchdog_.stalled()) {
        scene_->fault("teardown_progress_timeout");
    }
}

void ZeroCopyScene::frame_started() {
    if (!frame_) {
        frame_.emplace(frame_watchdog_, "zero_copy_frame");
    }
}

void ZeroCopyScene::frame_completed() { frame_.reset(); }

ZeroCopyScene::~ZeroCopyScene() = default;

void ZeroCopyScene::set_wake(std::function<void()> wake) {
    const std::lock_guard lock{wake_mutex_};
    wake_ = std::move(wake);
}

void ZeroCopyScene::wake() {
    const std::lock_guard lock{wake_mutex_};
    if (wake_) {
        wake_();
    }
}

ZeroCopyScene::Nodes ZeroCopyScene::nodes(const QQuickWindow* window) const {
    const std::lock_guard lock{nodes_mutex_};
    const auto here = static_cast<std::size_t>(std::count(node_windows_.begin(), node_windows_.end(), window));
    return Nodes{here, node_windows_.size() - here};
}

void ZeroCopyScene::set_window(QQuickWindow* window) {
    bool moved;
    {
        const std::lock_guard lock{nodes_mutex_};
        if (window && !owner_window_) {
            owner_window_.emplace(window);
        }
        moved = window && window != owner_window_->data();
        if (moved) {
            // Keep the binding consumed even if the original window is gone
            // or the item returns to it before restart.
            owner_window_->clear();
        }
        item_window_ = moved ? nullptr : window;
    }
    if (moved) {
        fault("video_window_changed");
    }
}

bool ZeroCopyScene::attached_to(const QQuickWindow* window) const {
    const std::lock_guard lock{nodes_mutex_};
    return window && item_window_ == window;
}

void ZeroCopyScene::process_pending_in(const QQuickWindow* window) {
    {
        const std::lock_guard lock{nodes_mutex_};
        if (!window || window != item_window_
            || std::any_of(node_windows_.begin(), node_windows_.end(),
                           [window](const QQuickWindow* node) { return node != window; })) {
            return;
        }
    }
    process_pending();
}

void ZeroCopyScene::node_created(const QQuickWindow* window) {
    const std::lock_guard lock{nodes_mutex_};
    node_windows_.push_back(window);
}

void ZeroCopyScene::node_destroyed(const QQuickWindow* window) {
    const std::lock_guard lock{nodes_mutex_};
    const auto found = std::find(node_windows_.begin(), node_windows_.end(), window);
    if (found != node_windows_.end()) {
        node_windows_.erase(found);
    }
}

void ZeroCopyScene::fault(std::string_view cause) {
    const std::lock_guard lock{fault_mutex_};
    if (!faulted_.exchange(true) && fault_) {
        fault_(cause);
    }
}

void ZeroCopyScene::check_progress() {
    if (!faulted() && presenter_.render_stalled(std::chrono::steady_clock::now())) {
        fault("render_progress_timeout");
    }
}

ZeroCopyScene::Gl* ZeroCopyScene::current_gl() {
    std::string error;
    if (gl_->bind(error)) {
        return gl_.get();
    }
    if (QOpenGLContext::currentContext()) {
        fault(error);
    }
    return nullptr;
}

void ZeroCopyScene::process_pending() {
    ++pending_passes_;
    if (!QOpenGLContext::currentContext()) {
        return;
    }
    const consumer::gpu::CallWatchdog::Scope scope{watchdog_, "zero_copy_release"};
    if (Gl* gl = current_gl()) {
        presenter_.process(*gl);
    }
}

void ZeroCopyScene::render(const QSGRenderNode::RenderState& state, const QSGRenderNode& node, const QMatrix4x4& model,
                           QSize viewport, QRectF crop) {
    // §9: the frame this node is part of is watched until Qt has submitted
    // and swapped it, past the last call made here.
    frame_started();
    if (faulted() || node.inheritedOpacity() <= 0.0F || node.rect().isEmpty()
        || (state.scissorEnabled() && state.scissorRect().isEmpty())) {
        return;
    }
    const consumer::gpu::CallWatchdog::Scope scope{watchdog_, "zero_copy_draw"};
    Gl* gl = current_gl();
    if (!gl) {
        return;
    }
    const auto draw = presenter_.prepare(*gl);
    if (!draw) {
        return;
    }
    auto& f = gl->functions();
    QOpenGLShaderProgram* program = gl->program();
    if (!program || !program->bind()) {
        presenter_.drawn(false);
        fault("gl_shader_failed");
        return;
    }
    f.glViewport(0, 0, viewport.width(), viewport.height());
    if (state.scissorEnabled()) {
        const auto scissor = state.scissorRect();
        f.glEnable(GL_SCISSOR_TEST);
        f.glScissor(scissor.x(), scissor.y(), scissor.width(), scissor.height());
    } else {
        f.glDisable(GL_SCISSOR_TEST);
    }
    if (state.stencilEnabled()) {
        f.glEnable(GL_STENCIL_TEST);
        f.glStencilFunc(GL_EQUAL, state.stencilValue(), ~0U);
        f.glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    } else {
        f.glDisable(GL_STENCIL_TEST);
    }
    f.glDisable(GL_DEPTH_TEST);
    f.glDisable(GL_CULL_FACE);
    f.glEnable(GL_BLEND);
    f.glBlendEquation(GL_FUNC_ADD);
    f.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    f.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    f.glDepthMask(GL_FALSE);
    f.glBindVertexArray(0);
    f.glBindBuffer(GL_ARRAY_BUFFER, 0);
    const QRectF rect = node.rect();
    const auto left = static_cast<GLfloat>(rect.left());
    const auto right = static_cast<GLfloat>(rect.right());
    const auto top = static_cast<GLfloat>(rect.top());
    const auto bottom = static_cast<GLfloat>(rect.bottom());
    // t = 0 is allocation row 0 (E5): it goes to the item's top edge.
    const GLfloat positions[] = {left, top, right, top, left, bottom, right, bottom};
    // The crop (review of #351) is scaled onto the whole rect, and samples are
    // clamped inside it so filtering never reads the stream margins around it
    // (external_crop_clamp, #355).
    const auto crop_left = static_cast<GLfloat>(crop.left());
    const auto crop_right = static_cast<GLfloat>(crop.left() + crop.width());
    const auto crop_top = static_cast<GLfloat>(crop.top());
    const auto crop_bottom = static_cast<GLfloat>(crop.top() + crop.height());
    const GLfloat coordinates[] = {crop_left, crop_top, crop_right, crop_top,
                                   crop_left, crop_bottom, crop_right, crop_bottom};
    // Drawn 1:1, sample the nearest texel, as the known-frame check and the
    // gpu_upload shader do (§16 gate 1: no filtering of the reference); scaled,
    // filter linearly.
    const QMatrix4x4 to_clip = *state.projectionMatrix() * model;
    const QPointF first = to_clip.map(rect.topLeft());
    const QPointF last = to_clip.map(rect.bottomRight());
    const double drawn_width = std::abs(last.x() - first.x()) * viewport.width() / 2.0;
    const double drawn_height = std::abs(last.y() - first.y()) * viewport.height() / 2.0;
    const bool one_to_one = std::abs(drawn_width - crop.width() * draw->frame.visible.width) < 0.5
        && std::abs(drawn_height - crop.height() * draw->frame.visible.height) < 0.5;
    const GLint filter = one_to_one ? GL_NEAREST : GL_LINEAR;
    // Filtered, the clamp also keeps chroma off the margin (#355).
    // Siting as the importer hints it: left is cosited horizontally only,
    // top_left on both axes, center on neither.
    const auto siting = draw->frame.colour.siting;
    const auto clamp_x = external_crop_clamp(crop.left(), crop.width(), draw->frame.visible.width, !one_to_one,
                                             siting != consumer::gpu::ChromaSiting::center);
    const auto clamp_y = external_crop_clamp(crop.top(), crop.height(), draw->frame.visible.height, !one_to_one,
                                             siting == consumer::gpu::ChromaSiting::top_left);
    program->setUniformValue("uv_min", QVector2D(clamp_x.min, clamp_y.min));
    program->setUniformValue("uv_max", QVector2D(clamp_x.max, clamp_y.max));
    program->setUniformValue("transform", *state.projectionMatrix() * model);
    program->setUniformValue("opacity", static_cast<float>(node.inheritedOpacity()));
    program->setUniformValue("picture", 0);
    f.glActiveTexture(GL_TEXTURE0);
    f.glBindTexture(kTextureExternal, draw->import.texture);
    f.glTexParameteri(kTextureExternal, GL_TEXTURE_MIN_FILTER, filter);
    f.glTexParameteri(kTextureExternal, GL_TEXTURE_MAG_FILTER, filter);
    f.glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, positions);
    f.glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, coordinates);
    f.glEnableVertexAttribArray(0);
    f.glEnableVertexAttribArray(1);
    f.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    f.glDisableVertexAttribArray(0);
    f.glDisableVertexAttribArray(1);
    f.glBindTexture(kTextureExternal, 0);
    program->release();
    const bool ok = f.glGetError() == GL_NO_ERROR;
    presenter_.drawn(ok);
    if (!ok) {
        fault("gl_draw_failed");
    }
}

void ZeroCopyScene::after_rendering() {
    if (!QOpenGLContext::currentContext()) {
        return;
    }
    const consumer::gpu::CallWatchdog::Scope scope{watchdog_, "zero_copy_fence"};
    if (Gl* gl = current_gl()) {
        presenter_.finish_pass(*gl);
    }
}

void ZeroCopyScene::swapped() {
    frame_completed();
    presenter_.swapped();
}

void ZeroCopyScene::invalidate() {
    frame_completed(); // no frame of this scene graph is submitted any more
    const consumer::gpu::CallWatchdog::Scope scope{watchdog_, "zero_copy_invalidate"};
    std::string error;
    if (QOpenGLContext::currentContext() && gl_->bind(error)) {
        presenter_.release(*gl_);
    } else {
        presenter_.context_lost(*gl_);
    }
    gl_->forget();
}

ZeroCopyNode::ZeroCopyNode(QQuickWindow* window, std::shared_ptr<ZeroCopyScene> scene)
    : window_(window), scene_(std::move(scene)) {
    after_rendering_ = QObject::connect(window, &QQuickWindow::afterRendering, window,
        [scene = scene_] { scene->after_rendering(); }, Qt::DirectConnection);
    swapped_ = QObject::connect(window, &QQuickWindow::frameSwapped, window,
        [scene = scene_] { scene->swapped(); }, Qt::DirectConnection);
    // After endFrame(), also for frames that are not swapped (grabs).
    frame_end_ = QObject::connect(window, &QQuickWindow::afterFrameEnd, window,
        [scene = scene_] { scene->frame_completed(); }, Qt::DirectConnection);
    invalidated_ = QObject::connect(window, &QQuickWindow::sceneGraphInvalidated, window,
        [scene = scene_] { scene->invalidate(); }, Qt::DirectConnection);
    scene_->node_created(window_);
}

ZeroCopyNode::~ZeroCopyNode() {
    QObject::disconnect(after_rendering_);
    QObject::disconnect(swapped_);
    QObject::disconnect(frame_end_);
    QObject::disconnect(invalidated_);
    releaseResources();
    scene_->node_destroyed(window_); // its window's cleanup is done
}

void ZeroCopyNode::sync(QRectF rect, QRectF crop) {
    rect_ = rect;
    crop_ = crop;
    markDirty(DirtyGeometry | DirtyMaterial);
}

void ZeroCopyNode::prepare() {
    // Qt 6.4.2's RHI keeps the model matrix on prepare()'s stack.
    model_ = matrix() ? *matrix() : QMatrix4x4{};
}

void ZeroCopyNode::render(const RenderState* state) {
    scene_->render(*state, *this, model_, window_->size() * window_->effectiveDevicePixelRatio(), crop_);
}

void ZeroCopyNode::releaseResources() { scene_->invalidate(); }

QRectF ZeroCopyNode::rect() const { return rect_; }

QSGRenderNode::RenderingFlags ZeroCopyNode::flags() const { return BoundedRectRendering; }

QSGRenderNode::StateFlags ZeroCopyNode::changedStates() const {
    return DepthState | StencilState | ScissorState | ColorState | BlendState | CullState | ViewportState;
}

} // namespace aa::display::quick_video
