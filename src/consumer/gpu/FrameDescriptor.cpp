// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/FrameDescriptor.hpp>

#include <algorithm>
#include <limits>

namespace aa::consumer::gpu {

namespace {

Refusal invalid(const char* cause) { return Refusal{GpuRefusal::invalid_descriptor, cause}; }

// a * b + c without wrapping; nullopt on overflow.
std::optional<std::uint64_t> extent(std::uint64_t offset, std::uint64_t pitch, std::uint64_t rows) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    if (rows != 0 && pitch > max / rows) {
        return std::nullopt;
    }
    const std::uint64_t bytes = pitch * rows;
    if (offset > max - bytes) {
        return std::nullopt;
    }
    return offset + bytes;
}

} // namespace

ColourResolution resolve_colour(const SignalledColour& signalled, std::uint32_t visible_height) {
    ColourResolution result;
    if (signalled.transfer == ColourTransfer::pq || signalled.transfer == ColourTransfer::hlg) {
        result.refusal = Refusal{GpuRefusal::colour_unsupported, "transfer"};
        return result;
    }
    if (signalled.transfer == ColourTransfer::other) {
        result.refusal = Refusal{GpuRefusal::colour_unsupported, "transfer"};
        return result;
    }
    if (signalled.primaries == ColourPrimaries::bt2020 || signalled.primaries == ColourPrimaries::other) {
        result.refusal = Refusal{GpuRefusal::colour_unsupported, "primaries"};
        return result;
    }
    if (signalled.matrix == ColourMatrix::bt2020 || signalled.matrix == ColourMatrix::other) {
        result.refusal = Refusal{GpuRefusal::colour_unsupported, "matrix"};
        return result;
    }
    if (signalled.siting == ChromaSiting::other) {
        result.refusal = Refusal{GpuRefusal::colour_unsupported, "chroma_siting"};
        return result;
    }
    ResolvedColour colour;
    if (signalled.matrix == ColourMatrix::unspecified) {
        colour.matrix = visible_height >= 720 ? ColourMatrix::bt709 : ColourMatrix::bt601;
        colour.matrix_defaulted = true;
    } else {
        colour.matrix = signalled.matrix;
    }
    if (signalled.range == ColourRange::unspecified) {
        colour.range = ColourRange::limited;
        colour.range_defaulted = true;
    } else {
        colour.range = signalled.range;
    }
    if (signalled.siting == ChromaSiting::unspecified) {
        colour.siting = ChromaSiting::left;
        colour.siting_defaulted = true;
    } else {
        colour.siting = signalled.siting;
    }
    result.colour = colour;
    return result;
}

std::optional<Refusal> validate_descriptor(const GpuFrame& frame, std::span<const AllocationInfo> allocations) {
    std::uint64_t bytes_per_sample = 0;
    if (frame.fourcc == kFourccNv12) {
        if (frame.bit_depth != 8) {
            return invalid("bit_depth");
        }
        bytes_per_sample = 1;
    } else if (frame.fourcc == kFourccP010) {
        if (frame.bit_depth != 10) {
            return invalid("bit_depth");
        }
        bytes_per_sample = 2;
    } else {
        return invalid("fourcc");
    }
    if (frame.plane_count != 2) {
        return invalid("plane_count");
    }
    // One fd names one allocation: contradictory identities are refused
    // before any bounds or overlap check relies on them.
    if (frame.planes[0].fd == frame.planes[1].fd && frame.planes[0].fd >= 0
        && frame.planes[0].allocation_id != frame.planes[1].allocation_id) {
        return invalid("fd_allocation_conflict");
    }
    if (frame.coded_width == 0 || frame.coded_height == 0 || frame.coded_width % 2 != 0
        || frame.coded_height % 2 != 0) {
        return invalid("coded_size");
    }
    if (frame.visible.width == 0 || frame.visible.height == 0) {
        return invalid("visible_size");
    }
    if (frame.visible.x != 0 || frame.visible.y != 0) {
        return Refusal{GpuRefusal::crop_unsupported, "crop_origin"};
    }
    if (frame.visible.width > frame.coded_width || frame.visible.height > frame.coded_height) {
        return invalid("visible_outside_coded");
    }
    if (frame.modifier == kModifierInvalid) {
        return invalid("modifier");
    }
    const std::uint64_t row_bytes = std::uint64_t{frame.coded_width} * bytes_per_sample;
    const std::array<std::uint64_t, 2> rows{frame.coded_height, frame.coded_height / 2U};
    std::array<std::uint64_t, 2> ends{};
    for (std::size_t plane = 0; plane < 2; ++plane) {
        const PlaneDescriptor& descriptor = frame.planes.at(plane);
        if (descriptor.fd < 0) {
            return invalid("plane_fd");
        }
        if (descriptor.allocation_id == 0) {
            return invalid("allocation_id");
        }
        if (descriptor.pitch < row_bytes) {
            return invalid("pitch");
        }
        const auto allocation = std::find_if(allocations.begin(), allocations.end(), [&](const AllocationInfo& info) {
            return info.allocation_id == descriptor.allocation_id;
        });
        if (allocation == allocations.end()) {
            return invalid("allocation_unknown");
        }
        const auto end = extent(descriptor.offset, descriptor.pitch, rows.at(plane));
        if (!end || *end > allocation->size) {
            return invalid("plane_out_of_bounds");
        }
        ends.at(plane) = *end;
    }
    const PlaneDescriptor& luma = frame.planes[0];
    const PlaneDescriptor& chroma = frame.planes[1];
    if (luma.allocation_id == chroma.allocation_id) {
        if (luma.fd != chroma.fd) {
            return invalid("shared_allocation_fd");
        }
        const bool chroma_after = chroma.offset >= ends[0];
        const bool chroma_before = ends[1] <= luma.offset;
        if (!chroma_after && !chroma_before) {
            return invalid("planes_overlap");
        }
    }
    return std::nullopt;
}

bool same_layout(const GpuFrame& a, const GpuFrame& b) noexcept {
    return a.coded_width == b.coded_width && a.coded_height == b.coded_height && a.visible == b.visible
        && a.fourcc == b.fourcc && a.bit_depth == b.bit_depth && a.plane_count == b.plane_count
        && a.planes == b.planes && a.modifier == b.modifier && a.layout_source == b.layout_source
        && a.colour == b.colour;
}

} // namespace aa::consumer::gpu
