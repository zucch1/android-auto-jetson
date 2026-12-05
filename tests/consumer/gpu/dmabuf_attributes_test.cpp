// SPDX-License-Identifier: GPL-3.0-or-later
// The EGL import attributes of a descriptor (pure; no display is opened).
#include "DmabufImport.hpp"

#include <gtest/gtest.h>

#include <map>

namespace aa::display::gpu_import {
namespace {

std::map<EGLint, EGLint> as_map(const std::vector<EGLint>& attributes) {
    std::map<EGLint, EGLint> result;
    EXPECT_FALSE(attributes.empty());
    EXPECT_EQ(attributes.back(), EGL_NONE);
    for (std::size_t i = 0; i + 1 < attributes.size(); i += 2) {
        EXPECT_TRUE(result.emplace(attributes[i], attributes[i + 1]).second);
    }
    return result;
}

TEST(DmabufAttributes, VisibleSizeBothPlanesFullModifierAndColourHints) {
    consumer::gpu::GpuFrame frame;
    frame.coded_width = 1920;
    frame.coded_height = 1088;
    frame.visible = consumer::gpu::Rect{0, 0, 1920, 1080};
    frame.fourcc = consumer::gpu::kFourccNv12;
    frame.planes[0] = consumer::gpu::PlaneDescriptor{41, 1, 0, 1920};
    frame.planes[1] = consumer::gpu::PlaneDescriptor{41, 1, 2211840, 1920};
    frame.modifier = 0x0300000000606014ULL;
    auto map = as_map(dmabuf_attributes(frame));
    EXPECT_EQ(map[EGL_HEIGHT], 1080);
    EXPECT_EQ(map[EGL_LINUX_DRM_FOURCC_EXT], static_cast<EGLint>(consumer::gpu::kFourccNv12));
    EXPECT_EQ(map[EGL_DMA_BUF_PLANE1_OFFSET_EXT], 2211840);
    EXPECT_EQ(map[EGL_DMA_BUF_PLANE1_FD_EXT], 41);
    for (const auto lo : {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT}) {
        EXPECT_EQ(map[lo], 0x00606014);
    }
    EXPECT_EQ(map[EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT], 0x03000000);
    EXPECT_EQ(map[EGL_YUV_COLOR_SPACE_HINT_EXT], EGL_ITU_REC709_EXT);
    EXPECT_EQ(map[EGL_SAMPLE_RANGE_HINT_EXT], EGL_YUV_NARROW_RANGE_EXT);
    EXPECT_EQ(map[EGL_YUV_CHROMA_HORIZONTAL_SITING_HINT_EXT], EGL_YUV_CHROMA_SITING_0_EXT);
    EXPECT_EQ(map[EGL_YUV_CHROMA_VERTICAL_SITING_HINT_EXT], EGL_YUV_CHROMA_SITING_0_5_EXT);

    frame.colour = consumer::gpu::ResolvedColour{consumer::gpu::ColourMatrix::bt601,
                                                 consumer::gpu::ColourRange::full,
                                                 consumer::gpu::ChromaSiting::center};
    map = as_map(dmabuf_attributes(frame));
    EXPECT_EQ(map[EGL_YUV_COLOR_SPACE_HINT_EXT], EGL_ITU_REC601_EXT);
    EXPECT_EQ(map[EGL_SAMPLE_RANGE_HINT_EXT], EGL_YUV_FULL_RANGE_EXT);
    EXPECT_EQ(map[EGL_YUV_CHROMA_HORIZONTAL_SITING_HINT_EXT], EGL_YUV_CHROMA_SITING_0_5_EXT);
}

} // namespace
} // namespace aa::display::gpu_import
