// SPDX-License-Identifier: GPL-3.0-or-later
// #85 route A layout probe (docs/gpu-video.md §3 rule 2, §8, §15).
//
// Evidence collector for allowlist entries, run by an operator on the Jetson
// through run-probe.sh. It is NOT part of the product and qualifies nothing by
// itself: the owner approves allowlist entries from its output.
//
// External interfaces are Linux V4L2 UAPI (linux/videodev2.h), Khronos
// EGL/GLES headers, and libv4l2's public API loaded with dlopen. No
// NVIDIA header, library or constant is used; modifiers come from the EGL
// driver's own eglQueryDmaBufModifiersEXT list.
//
// What it records for one clip:
//  - the product's platform fingerprint, collected in this process;
//  - the capture format, G_CROP, MIN_BUFFERS_FOR_CAPTURE, the granted count,
//    and per buffer and plane: QUERYBUF length / mem_offset / data_offset,
//    the EXPBUF fd, its inode and allocation size (lseek);
//  - the modifiers EGL lists for the fourcc, and for each (modifier, pitch)
//    candidate: import result and PSNR of the first frames against a
//    software-decoded I420 reference (whole frame, bottom and right 8-pixel
//    strips, and a vertically flipped control);
//  - with --second-clip: §8's "measured first" question. After draining the
//    first clip: STREAMOFF both queues, requeue the same CAPTURE buffers (no
//    REQBUFS), STREAMON both, decode the second clip (same size, other
//    parameter sets) and record any SOURCE_CHANGE, whether every output came
//    from a recorded buffer, and its pixels.
#include "probe_run.hpp"

#include <aa/consumer/gpu/PlatformProbe.hpp>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <link.h>

#include <climits>
#include <cstdlib>
#include <string>
#include <vector>

using namespace aa::gpu_probe;

namespace {

// ---- libv4l2 (public API, dlopen) ---------------------------------------------

V4l2 load_libv4l2(aa::consumer::gpu::FingerprintSources& sources) {
    void* library = dlopen("libv4l2.so.0", RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
        die("cannot load libv4l2.so.0: %s", dlerror());
    }
    link_map* map = nullptr;
    if (dlinfo(library, RTLD_DI_LINKMAP, &map) == 0 && map != nullptr && map->l_name != nullptr) {
        char resolved[PATH_MAX];
        sources.decoder_library = realpath(map->l_name, resolved) != nullptr ? resolved : map->l_name;
        sources.decoder_library_address = map->l_ld;
    }
    V4l2 api;
    api.open = reinterpret_cast<int (*)(const char*, int, ...)>(dlsym(library, "v4l2_open"));
    api.close = reinterpret_cast<int (*)(int)>(dlsym(library, "v4l2_close"));
    api.ioctl = reinterpret_cast<int (*)(int, unsigned long, ...)>(dlsym(library, "v4l2_ioctl"));
    if (api.open == nullptr || api.close == nullptr || api.ioctl == nullptr) {
        die("libv4l2.so.0 lacks v4l2_open/v4l2_close/v4l2_ioctl");
    }
    return api;
}

// ---- EGL / GLES ---------------------------------------------------------------

using QueryModifiers = EGLBoolean (*)(EGLDisplay, EGLint, EGLint, EGLuint64KHR*, EGLBoolean*, EGLint*);
using CreateImage = EGLImageKHR (*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint*);
using DestroyImage = EGLBoolean (*)(EGLDisplay, EGLImageKHR);
using TargetTexture = void (*)(GLenum, GLeglImageOES);

struct Gl {
    EGLDisplay display{EGL_NO_DISPLAY};
    EGLContext context{EGL_NO_CONTEXT};
    EGLSurface surface{EGL_NO_SURFACE};
    std::string vendor, version, extensions, gl_renderer, gl_extensions;
    QueryModifiers query_modifiers{};
    CreateImage create_image{};
    DestroyImage destroy_image{};
    TargetTexture target_texture{};
    GLuint program{}, fbo{}, color{}, external{};
    GLint position{-1};
    unsigned width{}, height{};
};

GLuint compile(GLenum type, const char* source) {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok == 0) {
        char log[1024] = {};
        glGetShaderInfoLog(shader, sizeof log, nullptr, log);
        die("shader compile failed: %s", log);
    }
    return shader;
}

void init_gl(Gl& gl) {
    gl.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major = 0;
    EGLint minor = 0;
    if (gl.display == EGL_NO_DISPLAY || eglInitialize(gl.display, &major, &minor) != EGL_TRUE) {
        die("eglInitialize failed (0x%x); run with DISPLAY set to the X server (E1, E11)", eglGetError());
    }
    gl.vendor = eglQueryString(gl.display, EGL_VENDOR);
    gl.version = eglQueryString(gl.display, EGL_VERSION);
    gl.extensions = eglQueryString(gl.display, EGL_EXTENSIONS);
    if (gl.extensions.find("EGL_EXT_image_dma_buf_import") == std::string::npos) {
        die("EGL_EXT_image_dma_buf_import missing");
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint config_attributes[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                                        EGL_NONE};
    EGLConfig config{};
    EGLint count = 0;
    if (eglChooseConfig(gl.display, config_attributes, &config, 1, &count) != EGL_TRUE || count < 1) {
        die("no EGL pbuffer config");
    }
    const EGLint surface_attributes[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    gl.surface = eglCreatePbufferSurface(gl.display, config, surface_attributes);
    const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    gl.context = eglCreateContext(gl.display, config, EGL_NO_CONTEXT, context_attributes);
    if (gl.surface == EGL_NO_SURFACE || gl.context == EGL_NO_CONTEXT
        || eglMakeCurrent(gl.display, gl.surface, gl.surface, gl.context) != EGL_TRUE) {
        die("EGL context setup failed (0x%x)", eglGetError());
    }
    gl.gl_renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    gl.gl_extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (gl.gl_extensions.find("GL_OES_EGL_image_external") == std::string::npos) {
        die("GL_OES_EGL_image_external missing");
    }
    gl.query_modifiers = reinterpret_cast<QueryModifiers>(eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
    gl.create_image = reinterpret_cast<CreateImage>(eglGetProcAddress("eglCreateImageKHR"));
    gl.destroy_image = reinterpret_cast<DestroyImage>(eglGetProcAddress("eglDestroyImageKHR"));
    gl.target_texture = reinterpret_cast<TargetTexture>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (gl.create_image == nullptr || gl.destroy_image == nullptr || gl.target_texture == nullptr) {
        die("EGLImage entry points missing");
    }
    const char* vertex = "attribute vec2 position;\nvarying vec2 uv;\n"
                         "void main() { uv = position * 0.5 + 0.5; gl_Position = vec4(position, 0.0, 1.0); }\n";
    const char* fragment = "#extension GL_OES_EGL_image_external : require\n"
                           "#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\nprecision mediump float;\n#endif\n"
                           "uniform samplerExternalOES picture;\nvarying vec2 uv;\n"
                           "void main() { gl_FragColor = texture2D(picture, uv); }\n";
    gl.program = glCreateProgram();
    glAttachShader(gl.program, compile(GL_VERTEX_SHADER, vertex));
    glAttachShader(gl.program, compile(GL_FRAGMENT_SHADER, fragment));
    glLinkProgram(gl.program);
    GLint linked = 0;
    glGetProgramiv(gl.program, GL_LINK_STATUS, &linked);
    if (linked == 0) {
        die("program link failed");
    }
    gl.position = glGetAttribLocation(gl.program, "position");
    glGenTextures(1, &gl.external);
    glGenFramebuffers(1, &gl.fbo);
    glGenTextures(1, &gl.color);
}

void size_target(Gl& gl, unsigned width, unsigned height) {
    if (gl.width == width && gl.height == height) {
        return;
    }
    glBindTexture(GL_TEXTURE_2D, gl.color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width), static_cast<GLsizei>(height), 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, gl.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gl.color, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        die("FBO incomplete at %ux%u", width, height);
    }
    gl.width = width;
    gl.height = height;
}

std::vector<std::pair<std::uint64_t, bool>> query_modifiers(Gl& gl, std::uint32_t format) {
    std::vector<std::pair<std::uint64_t, bool>> result;
    if (gl.query_modifiers == nullptr) {
        return result;
    }
    EGLint count = 0;
    if (gl.query_modifiers(gl.display, static_cast<EGLint>(format), 0, nullptr, nullptr, &count) != EGL_TRUE
        || count <= 0) {
        return result;
    }
    std::vector<EGLuint64KHR> modifiers(static_cast<std::size_t>(count));
    std::vector<EGLBoolean> external(static_cast<std::size_t>(count));
    if (gl.query_modifiers(gl.display, static_cast<EGLint>(format), count, modifiers.data(), external.data(), &count)
        != EGL_TRUE) {
        return result;
    }
    for (EGLint i = 0; i < count; ++i) {
        result.emplace_back(modifiers[static_cast<std::size_t>(i)], external[static_cast<std::size_t>(i)] == EGL_TRUE);
    }
    return result;
}

// Imports one picture as `candidate` says, samples it 1:1 nearest into RGBA8 and
// returns the rows top to bottom (row 0 = allocation row 0 = texture t 0).
bool sample(Gl& gl, const SampleRequest& candidate, std::vector<std::uint8_t>& rgba, int& error) {
    const bool has_modifier = candidate.has_modifier;
    const std::uint64_t modifier = candidate.modifier;
    const std::uint32_t pitch = candidate.pitch;
    const std::uint32_t format = candidate.format;
    const unsigned width = candidate.width;
    const unsigned height = candidate.height;
    const ImportPlane luma = candidate.luma;
    const ImportPlane chroma = candidate.chroma;
    const bool bt709 = candidate.bt709;
    std::vector<EGLint> attributes{
        EGL_WIDTH, static_cast<EGLint>(width), EGL_HEIGHT, static_cast<EGLint>(height),
        EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(format),
        EGL_DMA_BUF_PLANE0_FD_EXT, luma.fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<EGLint>(luma.offset),
        EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(pitch),
        EGL_DMA_BUF_PLANE1_FD_EXT, chroma.fd, EGL_DMA_BUF_PLANE1_OFFSET_EXT, static_cast<EGLint>(chroma.offset),
        EGL_DMA_BUF_PLANE1_PITCH_EXT, static_cast<EGLint>(pitch),
        EGL_YUV_COLOR_SPACE_HINT_EXT, bt709 ? EGL_ITU_REC709_EXT : EGL_ITU_REC601_EXT,
        EGL_SAMPLE_RANGE_HINT_EXT, EGL_YUV_NARROW_RANGE_EXT,
        EGL_YUV_CHROMA_HORIZONTAL_SITING_HINT_EXT, EGL_YUV_CHROMA_SITING_0_EXT,
        EGL_YUV_CHROMA_VERTICAL_SITING_HINT_EXT, EGL_YUV_CHROMA_SITING_0_5_EXT};
    if (has_modifier) {
        const auto lo = static_cast<EGLint>(modifier & 0xffffffffULL);
        const auto hi = static_cast<EGLint>(modifier >> 32U);
        attributes.insert(attributes.end(), {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, lo, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
                                             hi, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, lo,
                                             EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT, hi});
    }
    attributes.push_back(EGL_NONE);
    const EGLImageKHR image =
        gl.create_image(gl.display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
    if (image == EGL_NO_IMAGE_KHR) {
        error = eglGetError();
        return false;
    }
    size_target(gl, width, height);
    glBindFramebuffer(GL_FRAMEBUFFER, gl.fbo);
    glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    glUseProgram(gl.program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, gl.external);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl.target_texture(GL_TEXTURE_EXTERNAL_OES, image);
    bool ok = glGetError() == GL_NO_ERROR;
    if (ok) {
        static const GLfloat quad[] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
        glVertexAttribPointer(static_cast<GLuint>(gl.position), 2, GL_FLOAT, GL_FALSE, 0, quad);
        glEnableVertexAttribArray(static_cast<GLuint>(gl.position));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        rgba.assign(static_cast<std::size_t>(width) * height * 4, 0);
        glReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), GL_RGBA, GL_UNSIGNED_BYTE,
                     rgba.data());
        ok = glGetError() == GL_NO_ERROR;
    }
    glFinish(); // the buffer is requeued only after every use completed
    gl.destroy_image(gl.display, image);
    error = ok ? kEglSuccess : kEglBadAccess;
    return ok;
}

struct GlSampler final : Sampler {
    Gl& gl;
    explicit GlSampler(Gl& context) : gl(context) {}
    std::vector<std::pair<std::uint64_t, bool>> modifiers(std::uint32_t format) override {
        return query_modifiers(gl, format);
    }
    std::string describe(std::uint32_t format) override {
        const auto listed = query_modifiers(gl, format);
        std::string json = "\"vendor\":" + json_string(gl.vendor) + ",\"version\":" + json_string(gl.version)
            + ",\"gl_renderer\":" + json_string(gl.gl_renderer) + ",\"dma_buf_import_modifiers\":"
            + (gl.extensions.find("EGL_EXT_image_dma_buf_import_modifiers") != std::string::npos ? "true" : "false")
            + ",\"format\":" + json_string(fourcc_text(format)) + ",\"modifiers\":[";
        for (std::size_t i = 0; i < listed.size(); ++i) {
            json += (i != 0 ? "," : "") + std::string{"{\"modifier\":"} + json_string(hex64(listed[i].first))
                + ",\"external_only\":" + (listed[i].second ? "true" : "false") + "}";
        }
        return json + "]";
    }
    bool sample(const SampleRequest& request, std::vector<std::uint8_t>& rgba, int& error) override {
        return ::sample(gl, request, rgba, error);
    }
};

void usage() {
    std::fputs("usage: gpu-layout-probe --clip FILE --codec h264|h265 [--reference I420] [--device DEV]\n"
               "       [--second-clip FILE --second-reference I420] [--modifier HEX]... [--pitch N]...\n"
               "       [--matrix bt709|bt601] [--bit-depth 8|10] [--sweep-frames N] [--check-frames N]\n"
               "       [--extra-buffers N] [--drain auto|LIST of cmd-stop,empty-output] [--idle-ms N] [--limit-s N]\n"
               "       [--expected-pictures N] [--second-expected-pictures N] [--out FILE.json]\n"
               "exit: 0 evidence complete, 1 decoder or restart failure, 2 setup error, 3 evidence incomplete\n"
               "      (including a picture lost after the restart), 4 decoded only (no pixel check)\n",
               stderr);
    std::exit(2);
}

RunConfig parse(int argc, char** argv, std::string& out) {
    RunConfig options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        const auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
            }
            return argv[++i];
        };
        const auto number = [&]() -> std::uint64_t {
            const auto parsed = parse_u64(value());
            if (!parsed) {
                usage();
            }
            return *parsed;
        };
        if (arg == "--device") {
            options.device = value();
        } else if (arg == "--codec") {
            const std::string codec = value();
            if (codec == "h264") {
                options.codec = Codec::h264;
            } else if (codec == "h265") {
                options.codec = Codec::h265;
            } else {
                usage();
            }
        } else if (arg == "--clip") {
            options.clip_path = value();
        } else if (arg == "--reference") {
            options.reference = value();
        } else if (arg == "--second-clip") {
            options.second_clip_path = value();
        } else if (arg == "--second-reference") {
            options.second_reference = value();
        } else if (arg == "--out") {
            out = value();
        } else if (arg == "--modifier") {
            options.modifiers.push_back(number());
        } else if (arg == "--pitch") {
            options.pitches.push_back(static_cast<std::uint32_t>(number()));
        } else if (arg == "--matrix") {
            const std::string matrix = value();
            if (matrix != "bt709" && matrix != "bt601") {
                usage();
            }
            options.bt709 = matrix == "bt709";
        } else if (arg == "--bit-depth") {
            options.bit_depth = static_cast<unsigned>(number());
        } else if (arg == "--sweep-frames") {
            options.sweep_frames = static_cast<unsigned>(number());
        } else if (arg == "--check-frames") {
            options.check_frames = static_cast<unsigned>(number());
        } else if (arg == "--extra-buffers") {
            options.extra_buffers = static_cast<std::uint32_t>(number());
        } else if (arg == "--drain") {
            const auto drains = parse_drains(value());
            if (!drains) {
                usage();
            }
            options.drains = *drains;
        } else if (arg == "--expected-pictures") {
            options.expected_pictures = static_cast<unsigned>(number());
        } else if (arg == "--second-expected-pictures") {
            options.second_expected_pictures = static_cast<unsigned>(number());
        } else if (arg == "--idle-ms") {
            options.idle_ms = static_cast<unsigned>(number());
        } else if (arg == "--limit-s") {
            options.limit_s = static_cast<unsigned>(number());
        } else {
            usage();
        }
    }
    if (options.clip_path.empty() || options.check_frames < options.sweep_frames
        || (options.bit_depth != 8 && options.bit_depth != 10)) {
        usage();
    }
    return options;
}

} // namespace

int main(int argc, char** argv) {
    std::string out;
    RunConfig config = parse(argc, argv, out);
    config.clip = read_file(config.clip_path);
    if (!config.second_clip_path.empty()) {
        config.second_clip = read_file(config.second_clip_path);
    }
    Gl gl;
    init_gl(gl);
    GlSampler sampler{gl};
    aa::consumer::gpu::FingerprintSources sources;
    sources.egl_vendor = gl.vendor;
    sources.egl_version = gl.version;
    const V4l2 api = load_libv4l2(sources);
    const auto platform = aa::consumer::gpu::collect_platform_fingerprint(sources);
    if (platform.fingerprint) {
        config.platform_fingerprint = platform.fingerprint->canonical();
    } else if (platform.refusal) {
        std::fprintf(stderr, "gpu-layout-probe: platform fingerprint unavailable: %s\n",
                     platform.refusal->cause.c_str());
    }
    const RunReport report = run_experiment(api, sampler, config);
    if (out.empty()) {
        std::fputs(report.json.c_str(), stdout);
    } else {
        std::ofstream{out} << report.json;
    }
    std::fprintf(stderr, "%s\n", report.line.c_str());
    return report.status;
}
