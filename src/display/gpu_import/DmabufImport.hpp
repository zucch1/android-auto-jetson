// SPDX-License-Identifier: GPL-3.0-or-later
// EGL import of a decoder frame (docs/gpu-video.md §3, §4): the presentation
// library's side of route A, built on the Khronos EGL headers only; GL entry
// points come from eglGetProcAddress, so no GL library is linked. The
// known-frame checker and the presenter use the same attributes and sampler.
#pragma once

#include <aa/consumer/gpu/FrameDescriptor.hpp>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <optional>
#include <string>
#include <vector>

namespace aa::display::gpu_import {

inline constexpr unsigned int kTextureExternalOes = 0x8D65; // GL_TEXTURE_EXTERNAL_OES (Khronos registry)

// EGL_LINUX_DMA_BUF_EXT attributes for `frame`: the visible rectangle (at the
// coded origin, §3 "Crop"), both planes of NV12 with the descriptor's fds,
// offsets, pitches and full modifier, and the colour-space, range and
// chroma-siting hints (§3 "Colour": always passed). EGL_NONE terminated.
[[nodiscard]] std::vector<EGLint> dmabuf_attributes(const consumer::gpu::GpuFrame& frame);

// The default EGL display's identity, for the platform fingerprint (§3 rule
// 3). The display is initialised and left initialised: other users of the
// process (Qt) may hold it.
struct EglFacts final {
    std::string vendor;
    std::string version;
};
[[nodiscard]] std::optional<EglFacts> default_display_facts(std::string& error);

// The dma-buf import entry points of one initialised display.
class DmabufImporter final {
public:
    [[nodiscard]] static std::optional<DmabufImporter> load(EGLDisplay display, std::string& error);
    [[nodiscard]] EGLImageKHR create(const consumer::gpu::GpuFrame& frame, std::string& error) const;
    void destroy(EGLImageKHR image) const;
    // glEGLImageTargetTexture2DOES on the bound GL_TEXTURE_EXTERNAL_OES
    // texture; needs a current GLES context.
    void target_external(EGLImageKHR image) const;
    [[nodiscard]] EGLDisplay display() const noexcept { return display_; }

private:
    DmabufImporter() = default;
    EGLDisplay display_{EGL_NO_DISPLAY};
    PFNEGLCREATEIMAGEKHRPROC create_{};
    PFNEGLDESTROYIMAGEKHRPROC destroy_{};
    void* target_{};
};

// GLSL ES 1.00: the external sampler (§3 "Sampling": samplerExternalOES only).
// Attributes `position` (clip space) and `texture_coordinate` (t = 0 is
// allocation row 0, E5).
inline constexpr const char* kExternalVertexShader =
    "attribute vec2 position;\n"
    "attribute vec2 texture_coordinate;\n"
    "uniform mat4 transform;\n"
    "varying vec2 uv;\n"
    "void main() { uv = texture_coordinate; gl_Position = transform * vec4(position, 0.0, 1.0); }\n";
inline constexpr const char* kExternalFragmentShader =
    "#extension GL_OES_EGL_image_external : require\n"
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "uniform samplerExternalOES picture;\n"
    "uniform float opacity;\n"
    "varying vec2 uv;\n"
    "void main() { gl_FragColor = vec4(texture2D(picture, uv).rgb * opacity, opacity); }\n";

} // namespace aa::display::gpu_import
