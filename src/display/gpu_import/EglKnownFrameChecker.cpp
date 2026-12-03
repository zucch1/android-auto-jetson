// SPDX-License-Identifier: GPL-3.0-or-later
#include "EglKnownFrameChecker.hpp"

#include <GL/glcorearb.h> // types, constants and PFN types; no GL library is linked

#include <atomic>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <utility>

namespace aa::display::gpu_import {

namespace {

// Checker context ids live in their own range, apart from the presenter's.
std::atomic<consumer::gpu::GraphicsContextId> g_context_ids{1ULL << 62U};

// The GLES 2 entry points the checker uses (EGL_KHR_get_all_proc_addresses or
// EGL 1.5).
struct Gl {
    PFNGLCREATESHADERPROC CreateShader{};
    PFNGLSHADERSOURCEPROC ShaderSource{};
    PFNGLCOMPILESHADERPROC CompileShader{};
    PFNGLGETSHADERIVPROC GetShaderiv{};
    PFNGLDELETESHADERPROC DeleteShader{};
    PFNGLCREATEPROGRAMPROC CreateProgram{};
    PFNGLATTACHSHADERPROC AttachShader{};
    PFNGLLINKPROGRAMPROC LinkProgram{};
    PFNGLGETPROGRAMIVPROC GetProgramiv{};
    PFNGLDELETEPROGRAMPROC DeleteProgram{};
    PFNGLUSEPROGRAMPROC UseProgram{};
    PFNGLGETATTRIBLOCATIONPROC GetAttribLocation{};
    PFNGLGETUNIFORMLOCATIONPROC GetUniformLocation{};
    PFNGLUNIFORMMATRIX4FVPROC UniformMatrix4fv{};
    PFNGLUNIFORM1FPROC Uniform1f{};
    PFNGLUNIFORM1IPROC Uniform1i{};
    PFNGLVERTEXATTRIBPOINTERPROC VertexAttribPointer{};
    PFNGLENABLEVERTEXATTRIBARRAYPROC EnableVertexAttribArray{};
    PFNGLDRAWARRAYSPROC DrawArrays{};
    PFNGLGENTEXTURESPROC GenTextures{};
    PFNGLDELETETEXTURESPROC DeleteTextures{};
    PFNGLBINDTEXTUREPROC BindTexture{};
    PFNGLACTIVETEXTUREPROC ActiveTexture{};
    PFNGLTEXPARAMETERIPROC TexParameteri{};
    PFNGLTEXIMAGE2DPROC TexImage2D{};
    PFNGLGENFRAMEBUFFERSPROC GenFramebuffers{};
    PFNGLDELETEFRAMEBUFFERSPROC DeleteFramebuffers{};
    PFNGLBINDFRAMEBUFFERPROC BindFramebuffer{};
    PFNGLFRAMEBUFFERTEXTURE2DPROC FramebufferTexture2D{};
    PFNGLCHECKFRAMEBUFFERSTATUSPROC CheckFramebufferStatus{};
    PFNGLVIEWPORTPROC Viewport{};
    PFNGLPIXELSTOREIPROC PixelStorei{};
    PFNGLREADPIXELSPROC ReadPixels{};
    PFNGLFINISHPROC Finish{};
    PFNGLGETERRORPROC GetError{};
    PFNGLGETSTRINGPROC GetString{};

    bool load() {
        bool complete = true;
        const auto get = [&complete](auto& function, const char* name) {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(eglGetProcAddress(name));
            complete = complete && function != nullptr;
        };
        get(CreateShader, "glCreateShader");
        get(ShaderSource, "glShaderSource");
        get(CompileShader, "glCompileShader");
        get(GetShaderiv, "glGetShaderiv");
        get(DeleteShader, "glDeleteShader");
        get(CreateProgram, "glCreateProgram");
        get(AttachShader, "glAttachShader");
        get(LinkProgram, "glLinkProgram");
        get(GetProgramiv, "glGetProgramiv");
        get(DeleteProgram, "glDeleteProgram");
        get(UseProgram, "glUseProgram");
        get(GetAttribLocation, "glGetAttribLocation");
        get(GetUniformLocation, "glGetUniformLocation");
        get(UniformMatrix4fv, "glUniformMatrix4fv");
        get(Uniform1f, "glUniform1f");
        get(Uniform1i, "glUniform1i");
        get(VertexAttribPointer, "glVertexAttribPointer");
        get(EnableVertexAttribArray, "glEnableVertexAttribArray");
        get(DrawArrays, "glDrawArrays");
        get(GenTextures, "glGenTextures");
        get(DeleteTextures, "glDeleteTextures");
        get(BindTexture, "glBindTexture");
        get(ActiveTexture, "glActiveTexture");
        get(TexParameteri, "glTexParameteri");
        get(TexImage2D, "glTexImage2D");
        get(GenFramebuffers, "glGenFramebuffers");
        get(DeleteFramebuffers, "glDeleteFramebuffers");
        get(BindFramebuffer, "glBindFramebuffer");
        get(FramebufferTexture2D, "glFramebufferTexture2D");
        get(CheckFramebufferStatus, "glCheckFramebufferStatus");
        get(Viewport, "glViewport");
        get(PixelStorei, "glPixelStorei");
        get(ReadPixels, "glReadPixels");
        get(Finish, "glFinish");
        get(GetError, "glGetError");
        get(GetString, "glGetString");
        return complete;
    }
};

std::string code_error(const char* what, unsigned code) {
    char text[64];
    std::snprintf(text, sizeof text, "%s:0x%04x", what, code);
    return text;
}

GLuint compile(const Gl& gl, GLenum type, const char* source) {
    const GLuint shader = gl.CreateShader(type);
    gl.ShaderSource(shader, 1, &source, nullptr);
    gl.CompileShader(shader);
    GLint ok = 0;
    gl.GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok == 0) {
        gl.DeleteShader(shader);
        return 0;
    }
    return shader;
}

} // namespace

struct EglKnownFrameChecker::Context {
    Gl gl{};
    EGLDisplay display{EGL_NO_DISPLAY};
    EGLContext context{EGL_NO_CONTEXT};
    EGLSurface surface{EGL_NO_SURFACE};
    consumer::gpu::GraphicsContextId id{};
    GLuint program{};
    GLuint framebuffer{};
    GLuint colour{};
    GLint position{-1};
    GLint texture_coordinate{-1};

    bool make_current() const { return eglMakeCurrent(display, surface, surface, context) == EGL_TRUE; }

    void destroy() noexcept {
        if (context != EGL_NO_CONTEXT && gl.DeleteProgram != nullptr && make_current()) {
            gl.DeleteProgram(program);
            gl.DeleteFramebuffers(1, &framebuffer);
            gl.DeleteTextures(1, &colour);
        }
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (context != EGL_NO_CONTEXT) {
            eglDestroyContext(display, context);
        }
        if (surface != EGL_NO_SURFACE) {
            eglDestroySurface(display, surface);
        }
        context = EGL_NO_CONTEXT;
        surface = EGL_NO_SURFACE;
    }

    bool initialize(std::string& error) {
        if (eglBindAPI(EGL_OPENGL_ES_API) != EGL_TRUE) {
            error = code_error("eglBindAPI", static_cast<unsigned>(eglGetError()));
            return false;
        }
        const EGLint config_attributes[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                            EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                                            EGL_ALPHA_SIZE, 8, EGL_NONE};
        EGLConfig config{};
        EGLint count = 0;
        if (eglChooseConfig(display, config_attributes, &config, 1, &count) != EGL_TRUE || count < 1) {
            error = "no EGL pbuffer config";
            return false;
        }
        const EGLint surface_attributes[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
        surface = eglCreatePbufferSurface(display, config, surface_attributes);
        const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attributes);
        if (surface == EGL_NO_SURFACE || context == EGL_NO_CONTEXT || !make_current()) {
            error = code_error("egl_context", static_cast<unsigned>(eglGetError()));
            return false;
        }
        if (!gl.load()) {
            error = "missing GLES entry points";
            return false;
        }
        const char* extensions = reinterpret_cast<const char*>(gl.GetString(GL_EXTENSIONS));
        if (extensions == nullptr || std::strstr(extensions, "GL_OES_EGL_image_external") == nullptr) {
            error = "missing GL_OES_EGL_image_external";
            return false;
        }
        const GLuint vertex = compile(gl, GL_VERTEX_SHADER, kExternalVertexShader);
        const GLuint fragment = compile(gl, GL_FRAGMENT_SHADER, kExternalFragmentShader);
        program = gl.CreateProgram();
        gl.AttachShader(program, vertex);
        gl.AttachShader(program, fragment);
        gl.LinkProgram(program);
        gl.DeleteShader(vertex);
        gl.DeleteShader(fragment);
        GLint linked = 0;
        gl.GetProgramiv(program, GL_LINK_STATUS, &linked);
        if (vertex == 0 || fragment == 0 || linked == 0) {
            error = "external sampler program failed";
            return false;
        }
        position = gl.GetAttribLocation(program, "position");
        texture_coordinate = gl.GetAttribLocation(program, "texture_coordinate");
        gl.GenFramebuffers(1, &framebuffer);
        gl.GenTextures(1, &colour);
        id = g_context_ids.fetch_add(1) + 1;
        return gl.GetError() == GL_NO_ERROR;
    }
};

EglKnownFrameChecker::EglKnownFrameChecker(EglFacts facts, DmabufImporter importer)
    : facts_(std::move(facts)), importer_(importer) {}

EglKnownFrameChecker::~EglKnownFrameChecker() = default; // contexts end with their threads or the process

std::shared_ptr<EglKnownFrameChecker> EglKnownFrameChecker::create(std::string& error) {
    auto facts = default_display_facts(error);
    if (!facts) {
        return nullptr;
    }
    auto importer = DmabufImporter::load(eglGetDisplay(EGL_DEFAULT_DISPLAY), error);
    if (!importer) {
        return nullptr;
    }
    return std::shared_ptr<EglKnownFrameChecker>(new EglKnownFrameChecker(std::move(*facts), *importer));
}

EglKnownFrameChecker::Context* EglKnownFrameChecker::current(std::string& error) {
    const std::lock_guard lock{mutex_};
    auto& slot = contexts_[std::this_thread::get_id()];
    if (!slot) {
        auto context = std::make_unique<Context>();
        context->display = importer_.display();
        if (!context->initialize(error)) {
            context->destroy();
            contexts_.erase(std::this_thread::get_id());
            return nullptr;
        }
        slot = std::move(context);
    }
    if (!slot->make_current()) {
        error = code_error("eglMakeCurrent", static_cast<unsigned>(eglGetError()));
        return nullptr;
    }
    return slot.get();
}

consumer::gpu::GraphicsContextId EglKnownFrameChecker::context_id(std::string& error) {
    const Context* context = current(error);
    return context != nullptr ? context->id : 0;
}

bool EglKnownFrameChecker::sample(const consumer::gpu::GpuFrame& frame, const consumer::gpu::Rect& region,
                                  std::vector<std::uint8_t>& rgba, std::string& error, GpuUse* use) {
    const Context* context = current(error);
    if (context == nullptr) {
        return false;
    }
    const Gl& gl = context->gl;
    if (region.width == 0 || region.height == 0 || region.x + region.width > frame.visible.width
        || region.y + region.height > frame.visible.height) {
        error = "region outside the picture";
        return false;
    }
    const EGLImageKHR image = importer_.create(frame, error);
    if (image == EGL_NO_IMAGE_KHR) {
        return false;
    }
    if (use != nullptr) {
        use->touched = true;
    }
    GLuint texture = 0;
    gl.GenTextures(1, &texture);
    gl.BindTexture(kTextureExternalOes, texture);
    gl.TexParameteri(kTextureExternalOes, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(kTextureExternalOes, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.TexParameteri(kTextureExternalOes, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl.TexParameteri(kTextureExternalOes, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    importer_.target_external(image);
    const auto width = static_cast<GLsizei>(region.width);
    const auto height = static_cast<GLsizei>(region.height);
    gl.BindTexture(GL_TEXTURE_2D, context->colour);
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.BindFramebuffer(GL_FRAMEBUFFER, context->framebuffer);
    gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, context->colour, 0);
    bool ok = gl.CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE && gl.GetError() == GL_NO_ERROR;
    if (ok) {
        gl.Viewport(0, 0, width, height);
        gl.UseProgram(context->program);
        const GLfloat identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        gl.UniformMatrix4fv(gl.GetUniformLocation(context->program, "transform"), 1, GL_FALSE, identity);
        gl.Uniform1f(gl.GetUniformLocation(context->program, "opacity"), 1.0F);
        gl.Uniform1i(gl.GetUniformLocation(context->program, "picture"), 0);
        gl.ActiveTexture(GL_TEXTURE0);
        gl.BindTexture(kTextureExternalOes, texture);
        const auto normalised = [](std::uint32_t value, std::uint32_t size) {
            return static_cast<GLfloat>(value) / static_cast<GLfloat>(size);
        };
        const GLfloat left = normalised(region.x, frame.visible.width);
        const GLfloat right = normalised(region.x + region.width, frame.visible.width);
        const GLfloat top = normalised(region.y, frame.visible.height);
        const GLfloat bottom = normalised(region.y + region.height, frame.visible.height);
        // FBO row 0 (read first) samples the region's top row: 1:1, nearest.
        const GLfloat positions[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        const GLfloat coordinates[] = {left, top, right, top, left, bottom, right, bottom};
        const auto position = static_cast<GLuint>(context->position);
        const auto coordinate = static_cast<GLuint>(context->texture_coordinate);
        gl.VertexAttribPointer(position, 2, GL_FLOAT, GL_FALSE, 0, positions);
        gl.EnableVertexAttribArray(position);
        gl.VertexAttribPointer(coordinate, 2, GL_FLOAT, GL_FALSE, 0, coordinates);
        gl.EnableVertexAttribArray(coordinate);
        gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        rgba.assign(static_cast<std::size_t>(region.width) * region.height * 4, 0);
        gl.PixelStorei(GL_PACK_ALIGNMENT, 1);
        gl.ReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        const GLenum code = gl.GetError();
        ok = code == GL_NO_ERROR;
        if (!ok) {
            error = code_error("gl_sample", code);
        }
    } else {
        error = "framebuffer incomplete";
    }
    gl.Finish();
    const GLenum finished = gl.GetError();
    if (finished != GL_NO_ERROR) {
        ok = false;
        error = code_error("gl_finish", finished);
    }
    if (!ok && use != nullptr) {
        use->failed = true; // a GL error after the import: completion unproven
    }
    gl.DeleteTextures(1, &texture); // drops the texture's hold on the image
    importer_.destroy(image);
    return ok;
}

consumer::gpu::ContextFinishWitness EglKnownFrameChecker::finish() {
    std::string error;
    consumer::gpu::ContextFinishWitness witness;
    Context* context = current(error);
    if (context == nullptr) {
        return witness;
    }
    const Gl& gl = context->gl;
    witness.context = context->id;
    witness.context_current = eglGetCurrentContext() == context->context;
    gl.Finish();
    const GLenum code = gl.GetError();
    witness.finish_returned_without_error = code == GL_NO_ERROR;
    witness.context_live = code == GL_NO_ERROR && eglGetCurrentContext() == context->context;
    return witness;
}

consumer::gpu::KnownFrameVerdict EglKnownFrameChecker::check(const consumer::gpu::GpuFrame& frame) {
    consumer::gpu::KnownFrameVerdict verdict;
    const auto patches = consumer::gpu::known_patches(frame.visible.width, frame.visible.height);
    std::vector<std::uint8_t> rgba;
    verdict.imported = true;
    GpuUse use;
    for (std::size_t patch = 0; patch < patches.size(); ++patch) {
        if (!sample(frame, patches[patch], rgba, verdict.detail, &use)) {
            verdict.imported = false;
            break;
        }
        consumer::gpu::compare_known_patch(patch, rgba, verdict.pixels);
    }
    verdict.witness = finish();
    verdict.gpu_touched = use.touched;
    if (use.failed) {
        verdict.witness.finish_returned_without_error = false;
    }
    return verdict;
}

void EglKnownFrameChecker::release_thread() noexcept {
    std::unique_ptr<Context> context;
    {
        const std::lock_guard lock{mutex_};
        const auto found = contexts_.find(std::this_thread::get_id());
        if (found == contexts_.end()) {
            return;
        }
        context = std::move(found->second);
        contexts_.erase(found);
    }
    context->destroy();
    eglReleaseThread();
}

} // namespace aa::display::gpu_import
