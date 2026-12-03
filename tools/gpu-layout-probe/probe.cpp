// SPDX-License-Identifier: GPL-3.0-or-later
// #85 route A layout probe (docs/gpu-video.md §3 rule 2, §8, §15).
//
// Evidence collector for allowlist entries, run by an operator on the Jetson
// through run-probe.sh. It is NOT part of the product and qualifies nothing by
// itself: the owner approves allowlist entries from its output.
//
// Build inputs are public interfaces only: Linux V4L2 UAPI (linux/videodev2.h),
// Khronos EGL/GLES headers, and libv4l2's public API loaded with dlopen. No
// NVIDIA header, library or constant is used; modifiers come from the EGL
// driver's own eglQueryDmaBufModifiersEXT list.
//
// What it records for one clip:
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
#include "probe_core.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace aa::gpu_probe;

namespace {

constexpr std::uint32_t fourcc(char a, char b, char c, char d) {
    return static_cast<std::uint32_t>(a) | (static_cast<std::uint32_t>(b) << 8U)
        | (static_cast<std::uint32_t>(c) << 16U) | (static_cast<std::uint32_t>(d) << 24U);
}
constexpr std::uint32_t kDrmNv12 = fourcc('N', 'V', '1', '2');
constexpr std::uint32_t kDrmP010 = fourcc('P', '0', '1', '0');

[[noreturn]] void die(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::fputs("gpu-layout-probe: ", stderr);
    std::vfprintf(stderr, format, args);
    std::fputc('\n', stderr);
    va_end(args);
    std::exit(2);
}

std::string fourcc_text(std::uint32_t code) {
    std::string text;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        const char c = static_cast<char>((code >> shift) & 0xffU);
        text += (c >= 32 && c < 127) ? c : '?';
    }
    return text;
}

// ---- libv4l2 (public API, dlopen) ---------------------------------------------

struct V4l2 {
    int (*open)(const char*, int, ...){};
    int (*close)(int){};
    int (*ioctl)(int, unsigned long, ...){};
};

V4l2 load_libv4l2() {
    void* library = dlopen("libv4l2.so.0", RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
        die("cannot load libv4l2.so.0: %s", dlerror());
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

struct Candidate {
    bool has_modifier{};
    std::uint64_t modifier{};
    std::uint32_t pitch{};
    // results
    unsigned attempts{}, frames{}, import_failures{}, compared{};
    std::vector<std::uint64_t> hashes; // of the sampled pixels, one per imported frame
    double psnr_min{1e9}, psnr_sum{}, edge_min{1e9}, flipped_max{-1.0};
    EGLint last_error{EGL_SUCCESS};
};

struct ImportPlane {
    int fd;
    std::uint64_t offset;
};

// Imports one picture with `candidate`, samples it 1:1 nearest into RGBA8 and
// returns the rows top to bottom (row 0 = allocation row 0 = texture t 0).
bool sample(Gl& gl, const Candidate& candidate, std::uint32_t format, unsigned width, unsigned height,
            const ImportPlane& luma, const ImportPlane& chroma, bool bt709, std::vector<std::uint8_t>& rgba,
            EGLint& error) {
    std::vector<EGLint> attributes{
        EGL_WIDTH, static_cast<EGLint>(width), EGL_HEIGHT, static_cast<EGLint>(height),
        EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(format),
        EGL_DMA_BUF_PLANE0_FD_EXT, luma.fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<EGLint>(luma.offset),
        EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(candidate.pitch),
        EGL_DMA_BUF_PLANE1_FD_EXT, chroma.fd, EGL_DMA_BUF_PLANE1_OFFSET_EXT, static_cast<EGLint>(chroma.offset),
        EGL_DMA_BUF_PLANE1_PITCH_EXT, static_cast<EGLint>(candidate.pitch),
        EGL_YUV_COLOR_SPACE_HINT_EXT, bt709 ? EGL_ITU_REC709_EXT : EGL_ITU_REC601_EXT,
        EGL_SAMPLE_RANGE_HINT_EXT, EGL_YUV_NARROW_RANGE_EXT,
        EGL_YUV_CHROMA_HORIZONTAL_SITING_HINT_EXT, EGL_YUV_CHROMA_SITING_0_EXT,
        EGL_YUV_CHROMA_VERTICAL_SITING_HINT_EXT, EGL_YUV_CHROMA_SITING_0_5_EXT};
    if (candidate.has_modifier) {
        const auto lo = static_cast<EGLint>(candidate.modifier & 0xffffffffULL);
        const auto hi = static_cast<EGLint>(candidate.modifier >> 32U);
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
    error = ok ? EGL_SUCCESS : EGL_BAD_ACCESS;
    return ok;
}

// ---- V4L2 decode session ----------------------------------------------------------

struct OutputBuffer {
    int fd{-1};
    void* map{MAP_FAILED};
    std::size_t length{};
    bool queued{};
};

struct CapturePlane {
    std::uint32_t length{}, mem_offset{}, querybuf_data_offset{};
    int fd{-1};
    std::uint64_t inode{}, allocation_size{};
};

struct CaptureBuffer {
    std::uint32_t index{};
    std::vector<CapturePlane> planes;
};

struct Picture {
    std::uint32_t index{};
    std::uint64_t timestamp_us{};
    std::vector<std::uint32_t> bytesused, data_offset;
    bool last{}, error{};
};

struct Session {
    V4l2 api;
    int fd{-1};
    std::uint32_t coded_fourcc{};
    std::vector<std::uint32_t> offered_output;
    std::vector<OutputBuffer> output;
    std::vector<CaptureBuffer> capture;
    v4l2_format capture_format{};
    v4l2_rect visible{};
    bool crop_known{};
    std::uint32_t min_buffers{};
    std::uint32_t requested{}, granted{};
    bool capture_streaming{};
    unsigned source_changes{};
    bool eos_subscribed{};
};

int xioctl(Session& session, unsigned long request, void* argument) {
    for (;;) {
        const int result = session.api.ioctl(session.fd, request, argument);
        if (result == -1 && errno == EINTR) {
            continue;
        }
        return result;
    }
}

void require(Session& session, unsigned long request, void* argument, const char* name) {
    if (xioctl(session, request, argument) != 0) {
        die("%s failed: %s", name, std::strerror(errno));
    }
}

void open_session(Session& session, const std::string& device, Codec codec, std::uint32_t output_buffers) {
    session.api = load_libv4l2();
    session.fd = session.api.open(device.c_str(), O_RDWR | O_NONBLOCK);
    if (session.fd < 0) {
        die("v4l2_open(%s) failed: %s", device.c_str(), std::strerror(errno));
    }
    // Take the coded format from what the decoder offers (E3 recorded 'H265'
    // for H.265 where the UAPI names 'HEVC'), and check what S_FMT kept.
    for (std::uint32_t index = 0;; ++index) {
        v4l2_fmtdesc description{};
        description.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        description.index = index;
        if (xioctl(session, VIDIOC_ENUM_FMT, &description) != 0) {
            break;
        }
        session.offered_output.push_back(description.pixelformat);
    }
    const auto chosen = choose_coded_format(codec, session.offered_output);
    if (!chosen) {
        std::string offered;
        for (const auto code : session.offered_output) {
            offered += fourcc_text(code) + " ";
        }
        die("the decoder offers no %s OUTPUT format (offered: %s)", codec == Codec::h264 ? "H.264" : "H.265",
            offered.c_str());
    }
    session.coded_fourcc = *chosen;
    v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    format.fmt.pix_mp.pixelformat = session.coded_fourcc;
    format.fmt.pix_mp.num_planes = 1;
    format.fmt.pix_mp.plane_fmt[0].sizeimage = 4U * 1024U * 1024U;
    require(session, VIDIOC_S_FMT, &format, "S_FMT(OUTPUT)");
    if (format.fmt.pix_mp.pixelformat != session.coded_fourcc) {
        die("S_FMT(OUTPUT) kept %s instead of %s", fourcc_text(format.fmt.pix_mp.pixelformat).c_str(),
            fourcc_text(session.coded_fourcc).c_str());
    }
    v4l2_requestbuffers request{};
    request.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    request.memory = V4L2_MEMORY_MMAP;
    request.count = output_buffers;
    require(session, VIDIOC_REQBUFS, &request, "REQBUFS(OUTPUT)");
    for (std::uint32_t index = 0; index < request.count; ++index) {
        v4l2_plane planes[VIDEO_MAX_PLANES]{};
        v4l2_buffer buffer{};
        buffer.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = index;
        buffer.length = 1;
        buffer.m.planes = planes;
        require(session, VIDIOC_QUERYBUF, &buffer, "QUERYBUF(OUTPUT)");
        // v4l2_mmap of OUTPUT buffers fails with ENODEV here; EXPBUF + mmap works (E3).
        v4l2_exportbuffer exported{};
        exported.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        exported.index = index;
        exported.plane = 0;
        exported.flags = O_RDWR | O_CLOEXEC;
        require(session, VIDIOC_EXPBUF, &exported, "EXPBUF(OUTPUT)");
        OutputBuffer output;
        output.fd = exported.fd;
        output.length = planes[0].length;
        output.map = mmap(nullptr, output.length, PROT_READ | PROT_WRITE, MAP_SHARED, output.fd, 0);
        if (output.map == MAP_FAILED) {
            die("mmap(OUTPUT %u) failed: %s", index, std::strerror(errno));
        }
        session.output.push_back(output);
    }
    v4l2_event_subscription subscription{};
    subscription.type = V4L2_EVENT_SOURCE_CHANGE;
    require(session, VIDIOC_SUBSCRIBE_EVENT, &subscription, "SUBSCRIBE_EVENT(SOURCE_CHANGE)");
    // Recorded only: some decoders announce the end of a drain with this event.
    v4l2_event_subscription end_of_stream{};
    end_of_stream.type = V4L2_EVENT_EOS;
    session.eos_subscribed = xioctl(session, VIDIOC_SUBSCRIBE_EVENT, &end_of_stream) == 0;
    int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    require(session, VIDIOC_STREAMON, &type, "STREAMON(OUTPUT)");
}

bool queue_capture(Session& session, std::uint32_t index) {
    v4l2_plane planes[VIDEO_MAX_PLANES]{};
    v4l2_buffer buffer{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.index = index;
    buffer.length = session.capture_format.fmt.pix_mp.num_planes;
    buffer.m.planes = planes;
    return xioctl(session, VIDIOC_QBUF, &buffer) == 0;
}

void setup_capture(Session& session, std::uint32_t extra) {
    session.capture_format = {};
    session.capture_format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    require(session, VIDIOC_G_FMT, &session.capture_format, "G_FMT(CAPTURE)");
    v4l2_crop crop{};
    crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(session, VIDIOC_G_CROP, &crop) != 0) {
        crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        session.crop_known = xioctl(session, VIDIOC_G_CROP, &crop) == 0;
    } else {
        session.crop_known = true;
    }
    session.visible = session.crop_known
        ? crop.c
        : v4l2_rect{0, 0, session.capture_format.fmt.pix_mp.width, session.capture_format.fmt.pix_mp.height};
    v4l2_control control{};
    control.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE;
    session.min_buffers = xioctl(session, VIDIOC_G_CTRL, &control) == 0 ? static_cast<std::uint32_t>(control.value) : 0;
    v4l2_requestbuffers request{};
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    request.memory = V4L2_MEMORY_MMAP;
    request.count = session.min_buffers + extra;
    session.requested = request.count;
    require(session, VIDIOC_REQBUFS, &request, "REQBUFS(CAPTURE)");
    session.granted = request.count;
    const std::uint32_t plane_count = session.capture_format.fmt.pix_mp.num_planes;
    for (std::uint32_t index = 0; index < request.count; ++index) {
        v4l2_plane planes[VIDEO_MAX_PLANES]{};
        v4l2_buffer buffer{};
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = index;
        buffer.length = plane_count;
        buffer.m.planes = planes;
        require(session, VIDIOC_QUERYBUF, &buffer, "QUERYBUF(CAPTURE)");
        CaptureBuffer capture;
        capture.index = index;
        for (std::uint32_t plane = 0; plane < plane_count; ++plane) {
            v4l2_exportbuffer exported{};
            exported.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            exported.index = index;
            exported.plane = plane;
            exported.flags = O_RDONLY | O_CLOEXEC;
            require(session, VIDIOC_EXPBUF, &exported, "EXPBUF(CAPTURE)");
            CapturePlane record;
            record.length = planes[plane].length;
            record.mem_offset = planes[plane].m.mem_offset;
            record.querybuf_data_offset = planes[plane].data_offset;
            record.fd = exported.fd;
            struct stat info{};
            if (fstat(exported.fd, &info) == 0) {
                record.inode = static_cast<std::uint64_t>(info.st_ino);
            }
            const off_t end = lseek(exported.fd, 0, SEEK_END);
            record.allocation_size = end < 0 ? 0 : static_cast<std::uint64_t>(end);
            lseek(exported.fd, 0, SEEK_SET);
            capture.planes.push_back(record);
        }
        session.capture.push_back(capture);
        if (!queue_capture(session, index)) {
            die("QBUF(CAPTURE %u) failed: %s", index, std::strerror(errno));
        }
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    require(session, VIDIOC_STREAMON, &type, "STREAMON(CAPTURE)");
    session.capture_streaming = true;
}

// One drain request and what followed until the next one (or the end).
struct DrainAttempt {
    DrainMethod method{};
    int error{}; // errno of the request, 0 when accepted
    unsigned pictures_before{}, pictures_after{}, outputs_outstanding_before{};
    unsigned eos_events{};
    bool last_seen{};
    long waited_ms{};
};

// A CAPTURE dequeue that carried no picture, or the LAST flag.
struct MarkerBuffer {
    std::uint32_t flags{}, bytesused{};
    bool after_drain{};
};

struct FeedResult {
    unsigned aus_queued{}, pictures{}, empty_buffers{}, error_buffers{}, source_changes{}, eos_events{};
    bool last_seen{}, outputs_back{}, timed_out{}, idle_ended{};
    std::optional<unsigned> pictures_at_eos_event; // pictures dequeued when it first arrived
    unsigned outputs_outstanding{};
    std::vector<DrainAttempt> drains;
    std::vector<MarkerBuffer> markers;
    std::set<int> capture_errnos_after_drain; // distinct CAPTURE DQBUF errno values
    std::vector<std::uint64_t> picture_inodes;
};

struct FeedPolicy {
    std::uint32_t extra_buffers{2};
    std::vector<DrainMethod> drains; // tried in order until CAPTURE returns LAST
    std::chrono::milliseconds idle{3000}; // no progress for this long ends a drain attempt
    std::chrono::seconds limit{30};       // overall, not counting time spent on pixels
};

unsigned outputs_queued(const Session& session) {
    return static_cast<unsigned>(std::count_if(session.output.begin(), session.output.end(),
                                               [](const OutputBuffer& output) { return output.queued; }));
}

// Queues one OUTPUT buffer of `bytes` bytes already copied into its mapping.
bool queue_output(Session& session, OutputBuffer& output, std::uint32_t bytes, std::size_t timestamp_us) {
    v4l2_plane planes[VIDEO_MAX_PLANES]{};
    planes[0].bytesused = bytes;
    v4l2_buffer buffer{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.index = static_cast<std::uint32_t>(&output - session.output.data());
    buffer.length = 1;
    buffer.m.planes = planes;
    buffer.timestamp.tv_sec = static_cast<time_t>(timestamp_us / 1000000U);
    buffer.timestamp.tv_usec = static_cast<suseconds_t>(timestamp_us % 1000000U);
    if (xioctl(session, VIDIOC_QBUF, &buffer) != 0) {
        return false;
    }
    output.queued = true;
    return true;
}

// Sends one drain request. nullopt: it could not be sent yet (no free OUTPUT
// buffer for the empty-buffer method).
std::optional<int> request_drain(Session& session, DrainMethod method, std::size_t timestamp_us) {
    if (method == DrainMethod::decoder_cmd_stop) {
        v4l2_decoder_cmd command{};
        command.cmd = V4L2_DEC_CMD_STOP;
        return xioctl(session, VIDIOC_DECODER_CMD, &command) == 0 ? 0 : errno;
    }
    for (auto& output : session.output) {
        if (!output.queued) {
            return queue_output(session, output, 0, timestamp_us) ? 0 : errno;
        }
    }
    return std::nullopt;
}

template<class OnPicture>
FeedResult feed(Session& session, const std::vector<std::uint8_t>& clip, const std::vector<AccessUnit>& units,
                const FeedPolicy& policy, OnPicture&& on_picture) {
    using Clock = std::chrono::steady_clock;
    FeedResult result;
    std::size_t next = 0;
    std::size_t method = 0;
    bool requested = false; // the current drain method has been sent
    const auto started = Clock::now();
    auto last_progress = started;
    auto attempt_started = started;
    Clock::duration on_pixels{};
    const auto close_attempt = [&] {
        if (!requested || result.drains.empty()) {
            return;
        }
        DrainAttempt& attempt = result.drains.back();
        attempt.pictures_after = result.pictures - attempt.pictures_before;
        attempt.last_seen = result.last_seen;
        attempt.waited_ms = static_cast<long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - attempt_started).count());
    };
    for (;;) {
        if (Clock::now() - started - on_pixels > policy.limit) {
            result.timed_out = true;
            break;
        }
        bool progressed = false;
        for (;;) { // OUTPUT buffers coming back
            v4l2_plane planes[VIDEO_MAX_PLANES]{};
            v4l2_buffer buffer{};
            buffer.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            buffer.memory = V4L2_MEMORY_MMAP;
            buffer.length = 1;
            buffer.m.planes = planes;
            if (xioctl(session, VIDIOC_DQBUF, &buffer) != 0) {
                break;
            }
            session.output.at(buffer.index).queued = false;
            progressed = true;
        }
        for (auto& output : session.output) { // next access units
            if (next >= units.size()) {
                break;
            }
            if (output.queued) {
                continue;
            }
            const AccessUnit& unit = units[next];
            const std::size_t bytes = unit.end - unit.begin;
            if (bytes > output.length) {
                die("access unit %zu (%zu bytes) exceeds the OUTPUT buffer (%zu)", next, bytes, output.length);
            }
            std::memcpy(output.map, clip.data() + unit.begin, bytes);
            if (!queue_output(session, output, static_cast<std::uint32_t>(bytes), next)) {
                break; // retried on the next pass
            }
            ++next;
            ++result.aus_queued;
            progressed = true;
        }
        if (next >= units.size() && !requested && method < policy.drains.size()) {
            const unsigned outstanding = outputs_queued(session);
            if (const auto error = request_drain(session, policy.drains[method], next)) {
                requested = true;
                attempt_started = Clock::now();
                last_progress = attempt_started;
                result.drains.push_back(DrainAttempt{policy.drains[method], *error, result.pictures, 0, outstanding, 0,
                                                     false, 0});
            }
        }
        for (;;) { // events
            v4l2_event event{};
            if (xioctl(session, VIDIOC_DQEVENT, &event) != 0) {
                break;
            }
            if (event.type == V4L2_EVENT_SOURCE_CHANGE) {
                ++result.source_changes;
                ++session.source_changes;
                if (!session.capture_streaming) {
                    setup_capture(session, policy.extra_buffers);
                }
            } else if (event.type == V4L2_EVENT_EOS) {
                ++result.eos_events;
                if (requested) {
                    ++result.drains.back().eos_events;
                    if (!result.pictures_at_eos_event) {
                        result.pictures_at_eos_event = result.pictures;
                    }
                }
            }
            progressed = true;
        }
        if (session.capture_streaming) {
            for (;;) {
                v4l2_plane planes[VIDEO_MAX_PLANES]{};
                v4l2_buffer buffer{};
                buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                buffer.memory = V4L2_MEMORY_MMAP;
                buffer.length = session.capture_format.fmt.pix_mp.num_planes;
                buffer.m.planes = planes;
                if (xioctl(session, VIDIOC_DQBUF, &buffer) != 0) {
                    if (requested) {
                        result.capture_errnos_after_drain.insert(errno);
                    }
                    break;
                }
                progressed = true;
                Picture picture;
                picture.index = buffer.index;
                picture.timestamp_us = static_cast<std::uint64_t>(buffer.timestamp.tv_sec) * 1000000U
                    + static_cast<std::uint64_t>(buffer.timestamp.tv_usec);
                for (std::uint32_t plane = 0; plane < buffer.length; ++plane) {
                    picture.bytesused.push_back(planes[plane].bytesused);
                    picture.data_offset.push_back(planes[plane].data_offset);
                }
                picture.last = (buffer.flags & V4L2_BUF_FLAG_LAST) != 0;
                picture.error = (buffer.flags & V4L2_BUF_FLAG_ERROR) != 0;
                const bool has_picture = !picture.bytesused.empty() && picture.bytesused[0] > 0;
                if ((!has_picture || picture.last || picture.error) && result.markers.size() < 8) {
                    result.markers.push_back(MarkerBuffer{buffer.flags, has_picture ? picture.bytesused[0] : 0, requested});
                }
                if (picture.last) {
                    result.last_seen = true;
                }
                if (picture.error) {
                    ++result.error_buffers;
                } else if (has_picture) {
                    ++result.pictures;
                    result.picture_inodes.push_back(session.capture.at(buffer.index).planes.at(0).inode);
                    const auto before = Clock::now();
                    on_picture(picture);
                    on_pixels += Clock::now() - before;
                } else {
                    ++result.empty_buffers;
                }
                if (!picture.last) {
                    queue_capture(session, buffer.index);
                }
            }
        }
        if (result.last_seen && outputs_queued(session) == 0) {
            break;
        }
        if (progressed) {
            last_progress = Clock::now();
            continue;
        }
        if (next >= units.size() && Clock::now() - last_progress >= policy.idle) {
            // The idle bound: either try the next drain method, or give up.
            if (on_drain_idle(requested, result.last_seen, method, policy.drains.size()) == IdleStep::next_method) {
                close_attempt();
                ++method;
                requested = false;
                last_progress = Clock::now();
            } else {
                result.idle_ended = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    close_attempt();
    result.outputs_outstanding = outputs_queued(session);
    result.outputs_back = result.outputs_outstanding == 0;
    return result;
}

DecodeEvidence evidence_of(const FeedResult& result, const std::vector<AccessUnit>& units, unsigned requested) {
    DecodeEvidence evidence;
    evidence.aus_total = static_cast<unsigned>(units.size());
    evidence.aus_queued = result.aus_queued;
    evidence.expected = expected_pictures(units);
    evidence.requested = requested;
    evidence.pictures = result.pictures;
    evidence.error_buffers = result.error_buffers;
    evidence.drain_issued = !result.drains.empty();
    evidence.drain_accepted = std::any_of(result.drains.begin(), result.drains.end(),
                                          [](const DrainAttempt& attempt) { return attempt.error == 0; });
    evidence.last_seen = result.last_seen;
    evidence.outputs_back = result.outputs_back;
    evidence.timed_out = result.timed_out;
    evidence.idle_ended = result.idle_ended;
    evidence.eos_event = result.pictures_at_eos_event.has_value();
    return evidence;
}

std::string json_bool(bool value) { return value ? "true" : "false"; }

std::string json_strings(const std::vector<std::string>& values) {
    std::string text = "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        text += (i != 0 ? "," : "") + json_string(values[i]);
    }
    return text + "]";
}

// The members of a decode record, without braces.
std::string decode_json(const FeedResult& result, const DecodeEvidence& evidence, const DecodeVerdict& verdict) {
    std::string json = "\"aus_total\":" + std::to_string(evidence.aus_total)
        + ",\"aus_queued\":" + std::to_string(result.aus_queued)
        + ",\"pictures\":" + std::to_string(result.pictures)
        + ",\"pictures_expected\":" + std::to_string(evidence.expected)
        + ",\"pictures_requested\":" + std::to_string(evidence.requested)
        + ",\"empty_buffers\":" + std::to_string(result.empty_buffers)
        + ",\"error_buffers\":" + std::to_string(result.error_buffers)
        + ",\"source_changes\":" + std::to_string(result.source_changes)
        + ",\"eos_events\":" + std::to_string(result.eos_events)
        + ",\"pictures_after_eos_event\":"
        + (result.pictures_at_eos_event ? std::to_string(result.pictures - *result.pictures_at_eos_event)
                                        : std::string{"null"})
        + ",\"last_seen\":" + json_bool(result.last_seen)
        + ",\"outputs_back_after_drain\":" + json_bool(result.outputs_back)
        + ",\"outputs_outstanding\":" + std::to_string(result.outputs_outstanding)
        + ",\"timed_out\":" + json_bool(result.timed_out)
        + ",\"idle_bound_reached\":" + json_bool(result.idle_ended)
        + ",\"drain_complete\":" + json_bool(verdict.completion != Completion::none)
        + ",\"completion_basis\":" + json_string(completion_name(verdict.completion))
        + ",\"completion_notes\":" + json_strings(verdict.notes)
        + ",\"drain_completed_by\":"
        + (result.last_seen && !result.drains.empty() ? json_string(drain_method_name(result.drains.back().method))
                                                      : std::string{"null"})
        + ",\"drain_attempts\":[";
    for (std::size_t i = 0; i < result.drains.size(); ++i) {
        const DrainAttempt& attempt = result.drains[i];
        json += (i != 0 ? "," : "") + std::string{"{\"method\":"} + json_string(drain_method_name(attempt.method))
            + ",\"request_errno\":" + std::to_string(attempt.error)
            + ",\"pictures_before\":" + std::to_string(attempt.pictures_before)
            + ",\"pictures_after\":" + std::to_string(attempt.pictures_after)
            + ",\"outputs_outstanding_before\":" + std::to_string(attempt.outputs_outstanding_before)
            + ",\"eos_events\":" + std::to_string(attempt.eos_events)
            + ",\"last_seen\":" + json_bool(attempt.last_seen)
            + ",\"waited_ms\":" + std::to_string(attempt.waited_ms) + "}";
    }
    json += "],\"marker_buffers\":[";
    for (std::size_t i = 0; i < result.markers.size(); ++i) {
        const MarkerBuffer& marker = result.markers[i];
        json += (i != 0 ? "," : "") + std::string{"{\"flags\":"} + json_string(hex64(marker.flags))
            + ",\"bytesused\":" + std::to_string(marker.bytesused)
            + ",\"after_drain_request\":" + json_bool(marker.after_drain) + "}";
    }
    json += "],\"capture_dqbuf_errnos_after_drain\":[";
    bool first = true;
    for (const int error : result.capture_errnos_after_drain) {
        json += (first ? "" : ",") + std::to_string(error);
        first = false;
    }
    json += "],\"insufficient_evidence\":" + json_bool(!verdict.incomplete.empty())
        + ",\"incomplete_reasons\":" + json_strings(verdict.incomplete)
        + ",\"failure_reasons\":" + json_strings(verdict.failures);
    return json;
}

// §8 step 3: STREAMOFF both queues (which empties them), keep the same
// indexed CAPTURE allocations (no REQBUFS), requeue them and STREAMON both.
bool restart_without_reqbufs(Session& session) {
    int output = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    int capture = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(session, VIDIOC_STREAMOFF, &output) != 0 || xioctl(session, VIDIOC_STREAMOFF, &capture) != 0) {
        return false;
    }
    for (auto& buffer : session.output) {
        buffer.queued = false;
    }
    for (const auto& buffer : session.capture) {
        if (!queue_capture(session, buffer.index)) {
            return false;
        }
    }
    return xioctl(session, VIDIOC_STREAMON, &capture) == 0 && xioctl(session, VIDIOC_STREAMON, &output) == 0;
}

// A fresh look at one indexed allocation: EXPBUF plane 0, fstat and lseek.
// The new fd is closed unless the library handed back an fd it already gave
// us (E3 saw one fd shared by both planes), which `held_fd_returned` records.
std::optional<std::pair<std::uint64_t, std::uint64_t>> observe_identity(Session& session, std::uint32_t index,
                                                                         bool& held_fd_returned) {
    v4l2_exportbuffer exported{};
    exported.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    exported.index = index;
    exported.plane = 0;
    exported.flags = O_RDONLY | O_CLOEXEC;
    if (xioctl(session, VIDIOC_EXPBUF, &exported) != 0) {
        return std::nullopt;
    }
    struct stat info{};
    const bool stat_ok = fstat(exported.fd, &info) == 0;
    const off_t end = lseek(exported.fd, 0, SEEK_END);
    lseek(exported.fd, 0, SEEK_SET);
    bool held = false;
    for (const auto& buffer : session.capture) {
        for (const auto& plane : buffer.planes) {
            held = held || plane.fd == exported.fd;
        }
    }
    if (held) {
        held_fd_returned = true;
    } else {
        close(exported.fd);
    }
    if (!stat_ok || end < 0) {
        return std::nullopt;
    }
    return std::pair<std::uint64_t, std::uint64_t>{static_cast<std::uint64_t>(info.st_ino),
                                                   static_cast<std::uint64_t>(end)};
}

// ---- reference and options ------------------------------------------------------------

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream stream{path, std::ios::binary};
    if (!stream) {
        die("cannot read %s", path.c_str());
    }
    return {std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
}

struct Reference {
    std::FILE* file{};
    unsigned width{}, height{};
    bool bt709{true};
    std::optional<std::vector<std::uint8_t>> frame(unsigned index) const {
        if (file == nullptr) {
            return std::nullopt;
        }
        const std::size_t bytes = static_cast<std::size_t>(width) * height * 3 / 2;
        std::vector<std::uint8_t> i420(bytes);
        if (std::fseek(file, static_cast<long>(bytes * index), SEEK_SET) != 0
            || std::fread(i420.data(), 1, bytes, file) != bytes) {
            return std::nullopt;
        }
        return i420_to_rgba(i420.data(), width, height, bt709 ? Matrix::bt709 : Matrix::bt601);
    }
};

struct Options {
    std::string device{"/dev/v4l2-nvdec"};
    Codec codec{Codec::h264};
    std::string clip, reference, second_clip, second_reference, out;
    unsigned sweep_frames{3}, check_frames{30};
    std::uint32_t extra_buffers{2}, output_buffers{6};
    // Tried in this order; the next one only if the previous never produced LAST.
    std::vector<DrainMethod> drains{*parse_drains("auto")};
    unsigned idle_ms{3000}, limit_s{30};
    bool bt709{true};
    unsigned bit_depth{8};
    std::vector<std::uint64_t> modifiers; // empty: sweep every modifier EGL lists
    std::vector<std::uint32_t> pitches;   // empty: reported + aligned candidates
};

void usage() {
    std::fputs("usage: gpu-layout-probe --clip FILE --codec h264|h265 [--reference I420] [--device DEV]\n"
               "       [--second-clip FILE --second-reference I420] [--modifier HEX]... [--pitch N]...\n"
               "       [--matrix bt709|bt601] [--bit-depth 8|10] [--sweep-frames N] [--check-frames N]\n"
               "       [--extra-buffers N] [--drain auto|LIST of cmd-stop,empty-output] [--idle-ms N] [--limit-s N]\n"
               "       [--out FILE.json]\n"
               "exit: 0 evidence complete, 1 decoder failure, 2 setup error, 3 evidence incomplete\n",
               stderr);
    std::exit(2);
}

Options parse(int argc, char** argv) {
    Options options;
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
            options.clip = value();
        } else if (arg == "--reference") {
            options.reference = value();
        } else if (arg == "--second-clip") {
            options.second_clip = value();
        } else if (arg == "--second-reference") {
            options.second_reference = value();
        } else if (arg == "--out") {
            options.out = value();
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
        } else if (arg == "--idle-ms") {
            options.idle_ms = static_cast<unsigned>(number());
        } else if (arg == "--limit-s") {
            options.limit_s = static_cast<unsigned>(number());
        } else {
            usage();
        }
    }
    if (options.clip.empty() || options.check_frames < options.sweep_frames
        || (options.bit_depth != 8 && options.bit_depth != 10)) {
        usage();
    }
    return options;
}

PixelEvidence evidence_of(const Candidate& candidate) {
    return PixelEvidence{candidate.attempts, candidate.frames, candidate.compared, candidate.psnr_min,
                         candidate.edge_min};
}

// `required`: frames this candidate had to be imported AND compared on.
bool passes(const Candidate& candidate, unsigned required, double threshold) {
    return pixel_pass(evidence_of(candidate), required, threshold);
}

ImportRecord record_of(const Candidate& candidate) {
    return ImportRecord{candidate.has_modifier, candidate.modifier, candidate.pitch, candidate.attempts,
                        candidate.hashes};
}

std::vector<ImportRecord> records_of(const std::vector<Candidate>& candidates) {
    std::vector<ImportRecord> records;
    records.reserve(candidates.size());
    for (const auto& candidate : candidates) {
        records.push_back(record_of(candidate));
    }
    return records;
}

std::string modifier_json(bool has_modifier, std::uint64_t modifier) {
    return has_modifier ? json_string(hex64(modifier)) : std::string{"null"};
}

std::string candidate_json(const Candidate& candidate, unsigned required, double threshold, int import_class) {
    const CandidateVerdict verdict = judge(evidence_of(candidate), required, threshold);
    const bool pass = verdict.pixel_pass;
    std::string text = "{\"modifier\":";
    text += modifier_json(candidate.has_modifier, candidate.modifier);
    text += ",\"pitch\":" + std::to_string(candidate.pitch);
    text += ",\"frames_required\":" + std::to_string(required);
    text += ",\"frames_attempted\":" + std::to_string(candidate.attempts);
    text += ",\"frames_imported\":" + std::to_string(candidate.frames);
    text += ",\"import_failures\":" + std::to_string(candidate.import_failures);
    text += ",\"last_egl_error\":" + json_string(hex64(static_cast<std::uint64_t>(candidate.last_error)));
    text += ",\"frames_compared\":" + std::to_string(candidate.compared);
    if (candidate.compared > 0) {
        text += ",\"psnr_min_db\":" + json_number(candidate.psnr_min);
        text += ",\"psnr_mean_db\":" + json_number(candidate.psnr_sum / candidate.compared);
        text += ",\"edge_min_db\":" + json_number(candidate.edge_min);
        text += ",\"flipped_max_db\":" + json_number(candidate.flipped_max);
    }
    // Candidates sharing a class sampled bit-identical pixels on every frame.
    text += ",\"import_class\":" + (import_class < 0 ? std::string{"null"} : std::to_string(import_class));
    if (!candidate.hashes.empty()) {
        text += ",\"pixels_fnv1a64\":" + json_string(hex64(fnv1a64(
            reinterpret_cast<const std::uint8_t*>(candidate.hashes.data()),
            candidate.hashes.size() * sizeof(std::uint64_t))));
    }
    text += ",\"evidence_complete\":";
    text += verdict.evidence_complete ? "true" : "false";
    text += ",\"pixel_pass\":";
    text += pass ? "true" : "false";
    return text + "}";
}

void compare(Candidate& candidate, Gl& gl, const Session& session, const Picture& picture, unsigned display_index,
             const Reference& reference, std::uint32_t drm_format, bool bt709) {
    ++candidate.attempts;
    const CaptureBuffer& buffer = session.capture.at(picture.index);
    const unsigned width = session.visible.width;
    const unsigned height = session.visible.height;
    // Plane 0 at its dequeued data_offset; plane 1 at data_offset plus its
    // QUERYBUF mem_offset relative to plane 0's (E3's convention: plane 0's
    // mem_offset is 0 and plane 1's is the offset inside the allocation).
    const ImportPlane luma{buffer.planes.at(0).fd, picture.data_offset.at(0)};
    const std::uint64_t relative = buffer.planes.size() > 1
        ? std::uint64_t{buffer.planes[1].mem_offset} - std::uint64_t{buffer.planes[0].mem_offset}
        : std::uint64_t{candidate.pitch} * session.capture_format.fmt.pix_mp.height;
    const ImportPlane chroma{buffer.planes.size() > 1 ? buffer.planes[1].fd : buffer.planes[0].fd,
                             (picture.data_offset.size() > 1 ? picture.data_offset[1] : 0) + relative};
    std::vector<std::uint8_t> rgba;
    EGLint error = EGL_SUCCESS;
    if (!sample(gl, candidate, drm_format, width, height, luma, chroma, bt709, rgba, error)) {
        ++candidate.import_failures;
        candidate.last_error = error;
        return;
    }
    ++candidate.frames;
    candidate.hashes.push_back(fnv1a64(rgba.data(), rgba.size()));
    const auto expected = reference.frame(display_index);
    if (!expected) {
        return;
    }
    const double whole = psnr_rgba(rgba, *expected, width, height, 0, 0, width, height);
    const double bottom = psnr_rgba(rgba, *expected, width, height, 0, height > 8 ? height - 8 : 0, width, height);
    const double right = psnr_rgba(rgba, *expected, width, height, width > 8 ? width - 8 : 0, 0, width, height);
    const double flipped = psnr_rgba(rgba, *expected, width, height, 0, 0, width, height, true);
    ++candidate.compared;
    candidate.psnr_min = std::min(candidate.psnr_min, whole);
    candidate.psnr_sum += std::isinf(whole) ? 99.0 : whole;
    candidate.edge_min = std::min({candidate.edge_min, bottom, right});
    candidate.flipped_max = std::max(candidate.flipped_max, flipped);
}

std::string candidates_json(const std::vector<Candidate>& candidates, unsigned required, double threshold) {
    const auto classes = import_classes(records_of(candidates));
    std::string json = "[";
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        json += (i != 0 ? "," : "") + candidate_json(candidates[i], required, threshold, classes[i]);
    }
    return json + "]";
}

std::string pitch_json(const std::vector<Candidate>& sweep) {
    std::string json = "[";
    bool first = true;
    for (const auto& finding : pitch_findings(records_of(sweep))) {
        const auto list = [](const std::vector<std::uint32_t>& values) {
            std::string text = "[";
            for (std::size_t i = 0; i < values.size(); ++i) {
                text += (i != 0 ? "," : "") + std::to_string(values[i]);
            }
            return text + "]";
        };
        json += (first ? "" : ",") + std::string{"{\"modifier\":"}
            + modifier_json(finding.has_modifier, finding.modifier) + ",\"pitch_ignored_for_modifier\":"
            + (finding.effect == PitchEffect::untested ? "null" : finding.effect == PitchEffect::ignored ? "true" : "false")
            + ",\"pitches_compared\":" + list(finding.compared) + ",\"pitches_import_failed\":" + list(finding.failed)
            + ",\"frames_compared\":" + std::to_string(finding.frames) + "}";
        first = false;
    }
    return json + "]";
}

} // namespace

int main(int argc, char** argv) {
    const Options options = parse(argc, argv);
    const auto clip = read_file(options.clip);
    const auto units = split_access_units(clip, options.codec);
    if (units.empty() || !units.front().random_access) {
        die("%s does not start with a random-access access unit", options.clip.c_str());
    }
    Gl gl;
    init_gl(gl);
    Session session;
    open_session(session, options.device, options.codec, options.output_buffers);

    const std::uint32_t drm_format = options.bit_depth == 10 ? kDrmP010 : kDrmNv12;
    const auto listed = query_modifiers(gl, drm_format);
    const double threshold = options.bit_depth == 10 ? 44.0 : 50.0; // §16 gate 1

    std::vector<Candidate> candidates;
    std::vector<Candidate> passing;
    Reference reference;
    unsigned display_index = 0;
    const auto build_candidates = [&] {
        std::vector<std::pair<bool, std::uint64_t>> modifiers;
        if (options.modifiers.empty()) {
            modifiers.emplace_back(false, 0); // no modifier attribute
            for (const auto& [modifier, external] : listed) {
                modifiers.emplace_back(true, modifier);
            }
        } else {
            for (const auto modifier : options.modifiers) {
                modifiers.emplace_back(true, modifier);
            }
        }
        std::set<std::uint32_t> pitches{options.pitches.begin(), options.pitches.end()};
        if (pitches.empty()) {
            const std::uint64_t row = std::uint64_t{session.capture_format.fmt.pix_mp.width}
                * (options.bit_depth == 10 ? 2U : 1U);
            pitches.insert(session.capture_format.fmt.pix_mp.plane_fmt[0].bytesperline);
            for (const std::uint64_t alignment : {64U, 256U, 512U}) {
                pitches.insert(static_cast<std::uint32_t>(align_up(row, alignment)));
            }
            if (pitches.size() < 2) {
                // A second value, so whether pitch matters can be measured.
                pitches.insert(static_cast<std::uint32_t>(align_up(row + 1, 512U)));
            }
        }
        for (const auto& [has, modifier] : modifiers) {
            for (const auto pitch : pitches) {
                Candidate candidate;
                candidate.has_modifier = has;
                candidate.modifier = modifier;
                candidate.pitch = pitch;
                candidates.push_back(candidate);
            }
        }
    };
    if (!options.reference.empty()) {
        reference.file = std::fopen(options.reference.c_str(), "rb");
        if (reference.file == nullptr) {
            die("cannot open reference %s", options.reference.c_str());
        }
        reference.bt709 = options.bt709;
    }

    // The overall limit leaves room for every drain method's idle bound.
    const std::chrono::milliseconds idle{options.idle_ms};
    const auto limit = std::chrono::seconds{options.limit_s}
        + std::chrono::ceil<std::chrono::seconds>(idle * static_cast<long>(options.drains.size()));
    const FeedPolicy policy{options.extra_buffers, options.drains, idle, limit};
    const auto first = feed(session, clip, units, policy, [&](const Picture& picture) {
        if (candidates.empty()) {
            build_candidates();
            reference.width = session.visible.width;
            reference.height = session.visible.height;
        }
        if (display_index < options.sweep_frames) {
            for (auto& candidate : candidates) {
                compare(candidate, gl, session, picture, display_index, reference, drm_format, options.bt709);
            }
        } else if (display_index < options.check_frames) {
            if (display_index == options.sweep_frames) {
                for (auto& candidate : candidates) {
                    if (passes(candidate, options.sweep_frames, threshold) || (reference.file == nullptr && candidate.import_failures == 0
                                                         && candidate.frames > 0)) {
                        passing.push_back(candidate);
                    }
                }
            }
            for (auto& candidate : passing) {
                compare(candidate, gl, session, picture, display_index, reference, drm_format, options.bt709);
            }
        }
        ++display_index;
    });
    const DecodeEvidence first_evidence = evidence_of(first, units, options.check_frames);
    const DecodeVerdict first_verdict = assess_decode(first_evidence);
    std::vector<std::string> failures = first_verdict.failures;
    std::vector<std::string> incomplete = first_verdict.incomplete;

    std::string json = "{\"probe_version\":1";
    json += ",\"clip\":{\"path\":" + json_string(options.clip) + ",\"codec\":"
        + json_string(options.codec == Codec::h264 ? "h264" : "h265") + ",\"bytes\":" + std::to_string(clip.size())
        + ",\"access_units\":" + std::to_string(units.size()) + ",\"bit_depth\":" + std::to_string(options.bit_depth)
        + ",\"matrix\":" + json_string(options.bt709 ? "bt709" : "bt601") + "}";
    json += ",\"device\":" + json_string(options.device) + ",\"output_formats_offered\":[";
    for (std::size_t i = 0; i < session.offered_output.size(); ++i) {
        json += (i != 0 ? "," : "") + json_string(fourcc_text(session.offered_output[i]));
    }
    json += "],\"output_format\":" + json_string(fourcc_text(session.coded_fourcc));
    json += ",\"egl\":{\"vendor\":" + json_string(gl.vendor) + ",\"version\":" + json_string(gl.version)
        + ",\"gl_renderer\":" + json_string(gl.gl_renderer) + ",\"dma_buf_import_modifiers\":"
        + (gl.extensions.find("EGL_EXT_image_dma_buf_import_modifiers") != std::string::npos ? "true" : "false")
        + ",\"format\":" + json_string(fourcc_text(drm_format)) + ",\"modifiers\":[";
    for (std::size_t i = 0; i < listed.size(); ++i) {
        json += (i != 0 ? "," : "") + std::string{"{\"modifier\":"} + json_string(hex64(listed[i].first))
            + ",\"external_only\":" + (listed[i].second ? "true" : "false") + "}";
    }
    json += "]}";
    const auto& format = session.capture_format.fmt.pix_mp;
    json += ",\"capture\":{\"pixelformat\":" + json_string(fourcc_text(format.pixelformat))
        + ",\"width\":" + std::to_string(format.width) + ",\"height\":" + std::to_string(format.height)
        + ",\"num_planes\":" + std::to_string(format.num_planes) + ",\"bytesperline\":[";
    for (unsigned plane = 0; plane < format.num_planes; ++plane) {
        json += (plane != 0 ? "," : "") + std::to_string(format.plane_fmt[plane].bytesperline);
    }
    json += "],\"sizeimage\":[";
    for (unsigned plane = 0; plane < format.num_planes; ++plane) {
        json += (plane != 0 ? "," : "") + std::to_string(format.plane_fmt[plane].sizeimage);
    }
    json += "],\"colorspace\":" + std::to_string(format.colorspace) + ",\"ycbcr_enc\":"
        + std::to_string(format.ycbcr_enc) + ",\"quantization\":" + std::to_string(format.quantization)
        + ",\"visible\":{\"known\":" + (session.crop_known ? "true" : "false") + ",\"left\":"
        + std::to_string(session.visible.left) + ",\"top\":" + std::to_string(session.visible.top) + ",\"width\":"
        + std::to_string(session.visible.width) + ",\"height\":" + std::to_string(session.visible.height) + "}"
        + ",\"min_buffers_for_capture\":" + std::to_string(session.min_buffers) + ",\"requested\":"
        + std::to_string(session.requested) + ",\"granted\":" + std::to_string(session.granted) + ",\"buffers\":[";
    for (std::size_t i = 0; i < session.capture.size(); ++i) {
        const auto& buffer = session.capture[i];
        json += (i != 0 ? "," : "") + std::string{"{\"index\":"} + std::to_string(buffer.index) + ",\"planes\":[";
        for (std::size_t p = 0; p < buffer.planes.size(); ++p) {
            const auto& plane = buffer.planes[p];
            json += (p != 0 ? "," : "") + std::string{"{\"length\":"} + std::to_string(plane.length)
                + ",\"mem_offset\":" + std::to_string(plane.mem_offset) + ",\"querybuf_data_offset\":"
                + std::to_string(plane.querybuf_data_offset) + ",\"fd\":" + std::to_string(plane.fd)
                + ",\"inode\":" + std::to_string(plane.inode) + ",\"allocation_size\":"
                + std::to_string(plane.allocation_size) + "}";
        }
        json += "]}";
    }
    json += "]";
    if (!session.capture.empty() && session.capture[0].planes.size() > 1) {
        const std::uint64_t offset = std::uint64_t{session.capture[0].planes[1].mem_offset}
            - std::uint64_t{session.capture[0].planes[0].mem_offset};
        json += ",\"plane1_offset\":" + std::to_string(offset) + ",\"plane1_row_alignments\":{";
        bool first_pitch = true;
        for (const auto& candidate : candidates) {
            if (candidate.has_modifier) {
                continue; // one entry per pitch is enough
            }
            json += (first_pitch ? "" : ",") + json_string(std::to_string(candidate.pitch)) + ":[";
            const auto alignments = plane1_row_alignments(offset, candidate.pitch, format.height);
            for (std::size_t a = 0; a < alignments.size(); ++a) {
                json += (a != 0 ? "," : "") + std::to_string(alignments[a]);
            }
            json += "]";
            first_pitch = false;
        }
        json += "}";
    }
    json += "}";
    json += ",\"eos_event_subscribed\":" + json_bool(session.eos_subscribed);
    json += ",\"decode\":{" + decode_json(first, first_evidence, first_verdict) + "}";
    json += ",\"pixel_threshold_db\":" + json_number(threshold);
    json += ",\"sweep\":" + candidates_json(candidates, options.sweep_frames, threshold);
    json += ",\"pitch_sensitivity\":" + pitch_json(candidates);
    json += ",\"checked\":" + candidates_json(passing, options.check_frames, threshold);

    if (!options.second_clip.empty()) {
        // §8 "measured first": does the pool survive a restart into a real IDR
        // with other parameter sets?
        const auto second = read_file(options.second_clip);
        const auto second_units = split_access_units(second, options.codec);
        std::string skip;
        if (!first_verdict.all_expected_pictures) {
            skip = "the first decode delivered " + std::to_string(first.pictures) + " of "
                + std::to_string(first_evidence.expected) + " expected pictures";
        } else if (!first_verdict.failures.empty()) {
            skip = "the first decode failed: " + first_verdict.failures.front();
        } else if (first_verdict.completion == Completion::none) {
            skip = "the first decode's drain did not complete";
        } else if (second_units.empty()) {
            skip = "the second clip has no access unit";
        }
        // Identities recorded at allocation, per index; after the restart they
        // are observed again by a fresh EXPBUF + fstat, never from that record.
        IdentityMap recorded;
        for (const auto& buffer : session.capture) {
            recorded[buffer.index] = {buffer.planes.at(0).inode, buffer.planes.at(0).allocation_size};
        }
        const unsigned changes_before = session.source_changes;
        bool restarted = false;
        if (skip.empty()) {
            restarted = restart_without_reqbufs(session);
            if (!restarted) {
                failures.push_back(std::string{"reopen: restart without REQBUFS failed: "} + std::strerror(errno));
            }
        }
        IdentityMap after_restart;
        bool held_fd_returned = false;
        if (restarted) {
            for (const auto& buffer : session.capture) {
                if (const auto identity = observe_identity(session, buffer.index, held_fd_returned)) {
                    after_restart[buffer.index] = *identity;
                }
            }
        }
        const bool identities_kept = same_identities(recorded, after_restart);
        Reference second_reference;
        if (!options.second_reference.empty()) {
            second_reference.file = std::fopen(options.second_reference.c_str(), "rb");
            second_reference.width = session.visible.width;
            second_reference.height = session.visible.height;
            second_reference.bt709 = options.bt709;
        }
        std::vector<Candidate> reopen_candidates;
        for (const auto& candidate : passing) {
            if (passes(candidate, options.check_frames, threshold)) {
                Candidate fresh;
                fresh.has_modifier = candidate.has_modifier;
                fresh.modifier = candidate.modifier;
                fresh.pitch = candidate.pitch;
                reopen_candidates.push_back(fresh);
            }
        }
        unsigned second_index = 0;
        bool unrecorded = false;
        FeedResult reopened;
        if (restarted) {
            reopened = feed(session, second, second_units, policy, [&](const Picture& picture) {
                const auto observed = observe_identity(session, picture.index, held_fd_returned);
                const auto expected = recorded.find(picture.index);
                unrecorded = unrecorded || !observed || expected == recorded.end() || expected->second != *observed;
                if (second_index < options.check_frames) {
                    for (auto& candidate : reopen_candidates) {
                        compare(candidate, gl, session, picture, second_index, second_reference, drm_format,
                                options.bt709);
                    }
                }
                ++second_index;
            });
        }
        const DecodeEvidence evidence = evidence_of(reopened, second_units, options.check_frames);
        const DecodeVerdict verdict = assess_decode(evidence);
        if (restarted) {
            for (const auto& reason : verdict.failures) {
                failures.push_back("reopen: " + reason);
            }
            for (const auto& reason : verdict.incomplete) {
                incomplete.push_back("reopen: " + reason);
            }
        } else if (!skip.empty()) {
            incomplete.push_back("reopen not run: " + skip);
        }
        bool any_pixel_pass = false;
        for (const auto& candidate : reopen_candidates) {
            any_pixel_pass = any_pixel_pass || passes(candidate, options.check_frames, threshold);
        }
        const RestartEvidence restart{restarted, verdict.completion, reopened.outputs_back, reopened.timed_out,
                                      session.source_changes - changes_before, identities_kept, unrecorded,
                                      reopened.pictures, options.check_frames, any_pixel_pass};
        json += ",\"reopen\":{\"second_clip\":" + json_string(options.second_clip) + ",\"ran\":" + json_bool(restarted)
            + ",\"skip_reason\":" + (skip.empty() ? std::string{"null"} : json_string(skip))
            + ",\"restarted_without_reqbufs\":" + json_bool(restarted) + ",\"source_changes_after_restart\":"
            + std::to_string(session.source_changes - changes_before) + ","
            + decode_json(reopened, evidence, verdict)
            + ",\"identities_after_restart_match\":" + json_bool(identities_kept)
            + ",\"reexport_returned_held_fd\":" + json_bool(held_fd_returned)
            + ",\"output_from_unrecorded_buffer\":" + json_bool(unrecorded) + ",\"checked\":"
            + candidates_json(reopen_candidates, options.check_frames, threshold)
            + ",\"restart_fail_reasons\":" + json_strings(restarted ? restart_failures(restart)
                                                                    : std::vector<std::string>{})
            + ",\"restart_pass\":" + json_bool(restart_evidence_pass(restart)) + "}";
        if (second_reference.file != nullptr) {
            std::fclose(second_reference.file);
        }
    }
    const int status = exit_code(!failures.empty(), !incomplete.empty());
    const std::string outcome = status == kExitComplete ? "complete" : status == kExitFailed ? "failed" : "incomplete";
    json += ",\"result\":{\"outcome\":" + json_string(outcome) + ",\"exit_code\":" + std::to_string(status)
        + ",\"failure_reasons\":" + json_strings(failures) + ",\"incomplete_reasons\":" + json_strings(incomplete)
        + "}";
    json += "}\n";

    if (reference.file != nullptr) {
        std::fclose(reference.file);
    }
    int stream = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    xioctl(session, VIDIOC_STREAMOFF, &stream);
    stream = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    xioctl(session, VIDIOC_STREAMOFF, &stream);
    std::set<int> closed;
    for (const auto& buffer : session.capture) {
        for (const auto& plane : buffer.planes) {
            if (closed.insert(plane.fd).second) {
                close(plane.fd); // each distinct fd once: planes share one (E3)
            }
        }
    }
    for (const auto& output : session.output) {
        munmap(output.map, output.length);
        close(output.fd);
    }
    session.api.close(session.fd);

    if (options.out.empty()) {
        std::fputs(json.c_str(), stdout);
    } else {
        std::ofstream{options.out} << json;
    }
    std::string line = "gpu-layout-probe: result: " + outcome;
    const char* separator = ": ";
    for (const auto* reasons : {&failures, &incomplete}) {
        for (const auto& reason : *reasons) {
            line += separator + reason;
            separator = "; ";
        }
    }
    std::fprintf(stderr, "%s\n", line.c_str());
    return status;
}
