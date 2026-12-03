// SPDX-License-Identifier: GPL-3.0-or-later
#include "DmabufImport.hpp"

#include <algorithm>
#include <cstdio>
#include <string_view>

namespace aa::display::gpu_import {

namespace {

bool has_extension(const char* list, std::string_view name) {
    if (list == nullptr) {
        return false;
    }
    std::string_view rest{list};
    while (!rest.empty()) {
        const auto space = rest.find(' ');
        if (rest.substr(0, space) == name) {
            return true;
        }
        if (space == std::string_view::npos) {
            break;
        }
        rest.remove_prefix(space + 1);
    }
    return false;
}

std::string egl_error(const char* what) {
    char text[64];
    std::snprintf(text, sizeof text, "%s:0x%04x", what, static_cast<unsigned>(eglGetError()));
    return text;
}

} // namespace

std::vector<EGLint> dmabuf_attributes(const consumer::gpu::GpuFrame& frame) {
    using consumer::gpu::ChromaSiting;
    using consumer::gpu::ColourMatrix;
    using consumer::gpu::ColourRange;
    const auto as_int = [](std::uint64_t value) { return static_cast<EGLint>(static_cast<std::uint32_t>(value)); };
    std::vector<EGLint> attributes{
        EGL_WIDTH, as_int(frame.visible.width), EGL_HEIGHT, as_int(frame.visible.height),
        EGL_LINUX_DRM_FOURCC_EXT, as_int(frame.fourcc),
        EGL_DMA_BUF_PLANE0_FD_EXT, frame.planes[0].fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, as_int(frame.planes[0].offset),
        EGL_DMA_BUF_PLANE0_PITCH_EXT, as_int(frame.planes[0].pitch),
        EGL_DMA_BUF_PLANE1_FD_EXT, frame.planes[1].fd,
        EGL_DMA_BUF_PLANE1_OFFSET_EXT, as_int(frame.planes[1].offset),
        EGL_DMA_BUF_PLANE1_PITCH_EXT, as_int(frame.planes[1].pitch),
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, as_int(frame.modifier & 0xffffffffULL),
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, as_int(frame.modifier >> 32U),
        EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, as_int(frame.modifier & 0xffffffffULL),
        EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT, as_int(frame.modifier >> 32U),
        EGL_YUV_COLOR_SPACE_HINT_EXT,
        frame.colour.matrix == ColourMatrix::bt601 ? EGL_ITU_REC601_EXT : EGL_ITU_REC709_EXT,
        EGL_SAMPLE_RANGE_HINT_EXT,
        frame.colour.range == ColourRange::full ? EGL_YUV_FULL_RANGE_EXT : EGL_YUV_NARROW_RANGE_EXT,
        EGL_YUV_CHROMA_HORIZONTAL_SITING_HINT_EXT,
        frame.colour.siting == ChromaSiting::center ? EGL_YUV_CHROMA_SITING_0_5_EXT : EGL_YUV_CHROMA_SITING_0_EXT,
        EGL_YUV_CHROMA_VERTICAL_SITING_HINT_EXT,
        frame.colour.siting == ChromaSiting::top_left ? EGL_YUV_CHROMA_SITING_0_EXT : EGL_YUV_CHROMA_SITING_0_5_EXT,
        EGL_NONE};
    return attributes;
}

std::optional<EglFacts> default_display_facts(std::string& error) {
    const EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major = 0;
    EGLint minor = 0;
    if (display == EGL_NO_DISPLAY || eglInitialize(display, &major, &minor) != EGL_TRUE) {
        error = egl_error("eglInitialize");
        return std::nullopt;
    }
    const char* vendor = eglQueryString(display, EGL_VENDOR);
    const char* version = eglQueryString(display, EGL_VERSION);
    if (vendor == nullptr || version == nullptr) {
        error = egl_error("eglQueryString");
        return std::nullopt;
    }
    return EglFacts{vendor, version};
}

std::optional<DmabufImporter> DmabufImporter::load(EGLDisplay display, std::string& error) {
    const char* extensions = display == EGL_NO_DISPLAY ? nullptr : eglQueryString(display, EGL_EXTENSIONS);
    for (const char* name : {"EGL_EXT_image_dma_buf_import", "EGL_EXT_image_dma_buf_import_modifiers"}) {
        if (!has_extension(extensions, name)) {
            error = std::string{"missing "} + name;
            return std::nullopt;
        }
    }
    DmabufImporter importer;
    importer.display_ = display;
    importer.create_ = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    importer.destroy_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    importer.target_ = reinterpret_cast<void*>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (importer.create_ == nullptr || importer.destroy_ == nullptr || importer.target_ == nullptr) {
        error = "missing EGLImage entry points";
        return std::nullopt;
    }
    return importer;
}

EGLImageKHR DmabufImporter::create(const consumer::gpu::GpuFrame& frame, std::string& error) const {
    const auto attributes = dmabuf_attributes(frame);
    const EGLImageKHR image = create_(display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
    if (image == EGL_NO_IMAGE_KHR) {
        error = egl_error("eglCreateImageKHR");
    }
    return image;
}

void DmabufImporter::destroy(EGLImageKHR image) const {
    if (image != EGL_NO_IMAGE_KHR) {
        destroy_(display_, image);
    }
}

void DmabufImporter::target_external(EGLImageKHR image) const {
    // glEGLImageTargetTexture2DOES(GLenum, GLeglImageOES), with no GL header.
    using Target = void (*)(unsigned int, void*);
    reinterpret_cast<Target>(target_)(kTextureExternalOes, static_cast<void*>(image));
}

} // namespace aa::display::gpu_import
