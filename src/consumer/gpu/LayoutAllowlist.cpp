// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/LayoutAllowlist.hpp>

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <set>

namespace aa::consumer::gpu {

namespace {

Refusal unqualified(std::string cause) { return Refusal{GpuRefusal::layout_unqualified, std::move(cause)}; }

std::optional<std::uint64_t> align_up(std::uint64_t value, std::uint64_t alignment) {
    if (alignment == 0) {
        return std::nullopt;
    }
    const std::uint64_t remainder = value % alignment;
    if (remainder == 0) {
        return value;
    }
    const std::uint64_t pad = alignment - remainder;
    if (value > std::numeric_limits<std::uint64_t>::max() - pad) {
        return std::nullopt;
    }
    return value + pad;
}

std::optional<std::uint64_t> multiply(std::uint64_t a, std::uint64_t b) {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a) {
        return std::nullopt;
    }
    return a * b;
}

bool in_class(const LayoutEntry& entry, std::uint32_t width, std::uint32_t height) {
    return entry.min_coded_width <= width && width <= entry.max_coded_width && entry.min_coded_height <= height
        && height <= entry.max_coded_height;
}

std::atomic<std::uint64_t> g_allocation_ids{0};
std::atomic<std::uint64_t> g_capture_generations{0};
std::atomic<std::uint64_t> g_stream_ids{0};

} // namespace

std::string PlatformFingerprint::canonical() const {
    auto sorted = packages;
    std::sort(sorted.begin(), sorted.end());
    std::string text = "l4t=" + l4t_release + ";kernel=" + kernel_release + ";egl_vendor=" + egl_vendor
        + ";egl_version=" + egl_version;
    for (const auto& [name, version] : sorted) {
        text += ";pkg:" + name + '=' + version;
    }
    // After the packages, so a fingerprint recorded before these fields were
    // bound is a prefix of today's.
    text += ";module=" + module + ";decoder_library=" + decoder_library
        + ";decoder_library_digest=" + decoder_library_digest;
    return text;
}

std::string PlatformFingerprint::package_version(std::string_view name) const {
    for (const auto& [package, version] : packages) {
        if (package == name) {
            return version;
        }
    }
    return {};
}

LayoutAllowlist::LayoutAllowlist(std::vector<LayoutEntry> entries) : entries_(std::move(entries)) {}

namespace {

// The platform the approved entries were measured on: Orin Nano (p3767-0005 on
// the p3768 carrier), L4T R39.2.2, /dev/v4l2-nvdec through libnvv4l2 (#85,
// probe runs probefix-9/-10/-11 of #299). The approval covers this module and
// this library build only.
constexpr const char* kR3922Multimedia = "39.2.2-20261112230500";
constexpr const char* kR3922Fingerprint =
    "l4t=R39.2.2;kernel=6.8.12-1029-tegra;egl_vendor=NVIDIA;egl_version=1.5;pkg:libegl1=1.7.0-1build1;"
    "pkg:nvidia-l4t-3d-core=39.2.2-20261112230500;pkg:nvidia-l4t-core=39.2.2-20261112230500;"
    "pkg:nvidia-l4t-gstreamer=39.2.2-20261112230500;pkg:nvidia-l4t-kernel=6.8.12-tegra-39.2.2-20261112230500;"
    "pkg:nvidia-l4t-multimedia=39.2.2-20261112230500;pkg:nvidia-l4t-multimedia-openrm=39.2.2-20261112230500;"
    "module=nvidia,p3768-0000+p3767-0005-super;"
    "decoder_library=/usr/lib/aarch64-linux-gnu/nvidia/libnvv4l2.so;"
    "decoder_library_digest=fnv1a64:0c5c49c53c25f139:1092504";
constexpr std::uint64_t kR3922Modifier = 0x0300000000606014ULL; // NVIDIA block linear, h4 (E3, E14)
constexpr const char* kR3922Evidence =
    "#85: owner approval 2026-12-04; layout evidence probefix-9/-10/-11 (#299); live gpu_zero_copy pass 2026-12-06";

// One coded size per entry. `fixed` gives explicit plane-1 offset and
// allocation size (800x480, where no row alignment fits the measurement);
// otherwise pitch 64 and rows 128 derive the measured offsets and sizes.
LayoutEntry r3922_entry(protocol::VideoCodec codec, std::uint32_t width, std::uint32_t height, bool fixed) {
    LayoutEntry entry;
    entry.l4t_release = "R39.2.2";
    entry.multimedia_version = kR3922Multimedia;
    entry.route = DecoderRoute::v4l2;
    entry.codec = codec;
    entry.bit_depth = 8;
    entry.min_coded_width = entry.max_coded_width = width;
    entry.min_coded_height = entry.max_coded_height = height;
    entry.fingerprint = kR3922Fingerprint;
    entry.fourcc = kFourccNv12;
    entry.modifier = kR3922Modifier;
    entry.plane_count = 2;
    entry.distinct_fds = 1;
    if (fixed) {
        entry.pitch_alignment = 32;
        entry.fixed_plane1_offset = 442368;
        entry.fixed_allocation_size = 679936;
    } else {
        entry.pitch_alignment = 64;
        entry.plane1_row_alignment = 128;
        entry.chroma_row_alignment = 128;
        entry.allocation_alignment = 1;
    }
    entry.allocation_size_exact = true;
    // MIN_BUFFERS_FOR_CAPTURE measured with the known IDRs (E15).
    entry.progress_reserve = codec == protocol::VideoCodec::h264 ? 5U : 7U;
    entry.status = EntryStatus::approved;
    entry.evidence = kR3922Evidence;
    return entry;
}

std::vector<LayoutEntry> approved_entries() {
    std::vector<LayoutEntry> entries;
    for (const auto codec : {protocol::VideoCodec::h264, protocol::VideoCodec::h265}) {
        entries.push_back(r3922_entry(codec, 800, 480, true));
        entries.push_back(r3922_entry(codec, 1280, 720, false));
        entries.push_back(r3922_entry(codec, 1920, 1088, false));
        entries.push_back(r3922_entry(codec, 2560, 1440, false));
    }
    return entries;
}

} // namespace

const LayoutAllowlist& LayoutAllowlist::shipped() {
    // Owner-approved entries only (docs/gpu-video.md §3 rule 2). Never add a
    // provisional entry here. Each is tied to one exact platform fingerprint;
    // any other platform is refused.
    static const LayoutAllowlist allowlist{approved_entries()};
    return allowlist;
}

namespace {
DerivedLayout derived(const LayoutEntry& entry, std::uint32_t coded_width, std::uint32_t coded_height,
                      std::uint32_t pitch, std::uint64_t plane1_offset, std::uint64_t allocation) {
    DerivedLayout layout;
    layout.fourcc = entry.fourcc;
    layout.bit_depth = entry.bit_depth;
    layout.modifier = entry.modifier;
    layout.coded_width = coded_width;
    layout.coded_height = coded_height;
    layout.pitch = pitch;
    layout.plane1_offset = plane1_offset;
    layout.min_allocation_size = allocation;
    layout.allocation_size_exact = entry.allocation_size_exact;
    layout.plane_count = entry.plane_count;
    layout.distinct_fds = entry.distinct_fds;
    layout.progress_reserve = entry.progress_reserve;
    layout.status = entry.status;
    layout.evidence = entry.evidence;
    return layout;
}
} // namespace

std::optional<DerivedLayout> derive_layout(const LayoutEntry& entry, std::uint32_t coded_width,
                                           std::uint32_t coded_height) {
    std::uint64_t bytes_per_sample = 0;
    if (entry.fourcc == kFourccNv12 && entry.bit_depth == 8) {
        bytes_per_sample = 1;
    } else if (entry.fourcc == kFourccP010 && entry.bit_depth == 10) {
        bytes_per_sample = 2;
    } else {
        return std::nullopt;
    }
    // Route A exports one allocation for both planes (E3). Other shapes need
    // their own derivation rule before an entry can name them.
    const bool fixed = entry.fixed_plane1_offset != 0 || entry.fixed_allocation_size != 0;
    if (entry.plane_count != 2 || entry.distinct_fds != 1 || entry.modifier == kModifierInvalid
        || entry.pitch_alignment == 0 || coded_width == 0 || coded_height == 0 || coded_width % 2 != 0
        || coded_height % 2 != 0) {
        return std::nullopt;
    }
    if (fixed
            ? entry.fixed_plane1_offset == 0 || entry.fixed_allocation_size <= entry.fixed_plane1_offset
                || entry.min_coded_width != entry.max_coded_width || entry.min_coded_height != entry.max_coded_height
            : entry.plane1_row_alignment == 0 || entry.chroma_row_alignment == 0 || entry.allocation_alignment == 0) {
        return std::nullopt;
    }
    const auto pitch = align_up(std::uint64_t{coded_width} * bytes_per_sample, entry.pitch_alignment);
    if (fixed) {
        if (!pitch || *pitch > std::numeric_limits<std::uint32_t>::max()) {
            return std::nullopt;
        }
        // Each plane must fit the room the fixed offsets leave it.
        const auto luma = multiply(*pitch, coded_height);
        const auto chroma = multiply(*pitch, coded_height / 2U);
        if (!luma || !chroma || *luma > entry.fixed_plane1_offset
            || *chroma > entry.fixed_allocation_size - entry.fixed_plane1_offset) {
            return std::nullopt;
        }
        return derived(entry, coded_width, coded_height, static_cast<std::uint32_t>(*pitch),
                       entry.fixed_plane1_offset, entry.fixed_allocation_size);
    }
    const auto luma_rows = align_up(coded_height, entry.plane1_row_alignment);
    const auto chroma_rows = align_up(coded_height / 2U, entry.chroma_row_alignment);
    if (!pitch || !luma_rows || !chroma_rows || *pitch > std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
    }
    const auto plane1_offset = multiply(*pitch, *luma_rows);
    const auto chroma_bytes = multiply(*pitch, *chroma_rows);
    if (!plane1_offset || !chroma_bytes || *plane1_offset > std::numeric_limits<std::uint64_t>::max() - *chroma_bytes) {
        return std::nullopt;
    }
    const auto allocation = align_up(*plane1_offset + *chroma_bytes, entry.allocation_alignment);
    if (!allocation) {
        return std::nullopt;
    }
    return derived(entry, coded_width, coded_height, static_cast<std::uint32_t>(*pitch), *plane1_offset, *allocation);
}

LayoutLookup LayoutAllowlist::find(const LayoutQuery& query) const { return lookup(query, false); }

LayoutLookup LayoutAllowlist::find_for_qualification_harness(const LayoutQuery& query) const {
    return lookup(query, true);
}

LayoutLookup LayoutAllowlist::lookup(const LayoutQuery& query, bool allow_provisional) const {
    LayoutLookup lookup;
    std::vector<const LayoutEntry*> configured;
    for (const LayoutEntry& entry : entries_) {
        if (entry.route == query.route && entry.codec == query.codec && entry.bit_depth == query.bit_depth
            && in_class(entry, query.coded_width, query.coded_height)) {
            configured.push_back(&entry);
        }
    }
    if (configured.empty()) {
        lookup.refusal = unqualified("unknown_configuration");
        return lookup;
    }
    const std::string multimedia = query.platform.package_version(kMultimediaPackage);
    std::vector<const LayoutEntry*> listed;
    for (const LayoutEntry* entry : configured) {
        if (!query.platform.l4t_release.empty() && entry->l4t_release == query.platform.l4t_release
            && !multimedia.empty() && entry->multimedia_version == multimedia) {
            listed.push_back(entry);
        }
    }
    if (listed.empty()) {
        lookup.refusal = unqualified("platform_unlisted");
        return lookup;
    }
    if (listed.size() > 1) {
        lookup.refusal = unqualified("ambiguous_entries");
        return lookup;
    }
    const LayoutEntry& entry = *listed.front();
    // Fail closed: an unknown module or decoder library matches no entry.
    if (query.platform.module.empty() || query.platform.decoder_library.empty()
        || query.platform.decoder_library_digest.empty() || entry.fingerprint != query.platform.canonical()) {
        lookup.refusal = unqualified("fingerprint_changed");
        return lookup;
    }
    if (entry.status != EntryStatus::approved && !allow_provisional) {
        lookup.refusal = unqualified("entry_not_approved");
        return lookup;
    }
    lookup.layout = derive_layout(entry, query.coded_width, query.coded_height);
    if (!lookup.layout) {
        lookup.refusal = unqualified("derivation_invalid");
    }
    return lookup;
}

PoolCheck check_pool(const DerivedLayout& layout, const ObservedPool& pool) {
    PoolCheck result;
    result.status = layout.status;
    const auto fail = [&result](const char* what) {
        result.buffers.clear();
        result.refusal = unqualified(std::string{"pool_check:"} + what);
        return result;
    };
    if (pool.fourcc != layout.fourcc) {
        return fail("fourcc");
    }
    if (pool.coded_width != layout.coded_width || pool.coded_height != layout.coded_height) {
        return fail("coded_size");
    }
    if (pool.visible.x != 0 || pool.visible.y != 0) {
        result.refusal = Refusal{GpuRefusal::crop_unsupported, "crop_origin"};
        return result;
    }
    if (pool.visible.width == 0 || pool.visible.height == 0 || pool.visible.width > pool.coded_width
        || pool.visible.height > pool.coded_height) {
        return fail("visible");
    }
    if (pool.buffers.empty()) {
        return fail("empty");
    }
    if (pool.buffers.size() < std::size_t{layout.progress_reserve} + kPresenterCredits) {
        return fail("budget");
    }
    std::map<int, std::uint64_t> fd_inodes;
    for (const ObservedBuffer& buffer : pool.buffers) {
        for (const ObservedPlane& plane : buffer.planes) {
            const auto [found, inserted] = fd_inodes.emplace(plane.fd, plane.inode);
            if (!inserted && found->second != plane.inode) {
                return fail("fd_identity");
            }
        }
    }
    std::set<std::uint64_t> inodes;
    std::set<std::uint32_t> indices;
    for (const ObservedBuffer& buffer : pool.buffers) {
        if (!indices.insert(buffer.index).second) {
            return fail("index");
        }
        if (buffer.planes.size() != layout.plane_count) {
            return fail("plane_count");
        }
        std::set<std::uint64_t> buffer_inodes;
        std::vector<int> fds;
        for (const ObservedPlane& plane : buffer.planes) {
            if (plane.fd < 0 || plane.inode == 0) {
                return fail("fd");
            }
            buffer_inodes.insert(plane.inode);
            if (std::find(fds.begin(), fds.end(), plane.fd) == fds.end()) {
                fds.push_back(plane.fd);
            }
        }
        if (buffer_inodes.size() != layout.distinct_fds || fds.size() != layout.distinct_fds) {
            return fail("distinct_allocations");
        }
        const std::uint64_t size = buffer.planes.front().allocation_size;
        for (const ObservedPlane& plane : buffer.planes) {
            if (plane.allocation_size != size) {
                return fail("allocation_size");
            }
        }
        if (layout.allocation_size_exact ? size != layout.min_allocation_size : size < layout.min_allocation_size) {
            return fail("allocation_size");
        }
        if (buffer.planes[0].reported_offset != 0) {
            return fail("plane0_offset");
        }
        if (buffer.planes[1].reported_offset != layout.plane1_offset) {
            return fail("plane1_offset");
        }
        if (!inodes.insert(*buffer_inodes.begin()).second) {
            return fail("aliased_buffers");
        }
        QualifiedBuffer qualified;
        qualified.index = buffer.index;
        qualified.inode = *buffer_inodes.begin();
        qualified.allocation_size = size;
        qualified.distinct_fds = fds;
        GpuFrame& frame = qualified.layout;
        frame.coded_width = layout.coded_width;
        frame.coded_height = layout.coded_height;
        frame.visible = pool.visible;
        frame.fourcc = layout.fourcc;
        frame.bit_depth = layout.bit_depth;
        frame.plane_count = 2;
        const std::uint64_t allocation_id = next_allocation_id();
        frame.planes[0] = PlaneDescriptor{buffer.planes[0].fd, allocation_id, 0, layout.pitch};
        frame.planes[1] = PlaneDescriptor{buffer.planes[1].fd, allocation_id, layout.plane1_offset, layout.pitch};
        frame.modifier = layout.modifier;
        frame.layout_source = LayoutSource::qualified;
        const AllocationInfo info{allocation_id, size};
        if (const auto refusal = validate_descriptor(frame, std::span<const AllocationInfo>{&info, 1})) {
            result.buffers.clear();
            result.refusal = refusal->code == GpuRefusal::invalid_descriptor
                ? unqualified("pool_check:descriptor:" + refusal->cause)
                : *refusal;
            return result;
        }
        result.buffers.push_back(std::move(qualified));
    }
    return result;
}

std::uint64_t next_allocation_id() noexcept { return g_allocation_ids.fetch_add(1) + 1; }
std::uint64_t next_capture_generation() noexcept { return g_capture_generations.fetch_add(1) + 1; }
std::uint64_t next_stream_id() noexcept { return g_stream_ids.fetch_add(1) + 1; }

std::size_t ImportCacheKeyHash::operator()(const ImportCacheKey& key) const noexcept {
    std::uint64_t hash = 1469598103934665603ULL;
    for (const std::uint64_t part : {key.graphics_generation, key.capture_generation, key.allocation_id}) {
        hash ^= part + 0x9e3779b97f4a7c15ULL + (hash << 6U) + (hash >> 2U);
    }
    return static_cast<std::size_t>(hash);
}

} // namespace aa::consumer::gpu
