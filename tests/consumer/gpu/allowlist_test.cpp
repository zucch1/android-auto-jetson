// SPDX-License-Identifier: GPL-3.0-or-later
#include "GpuFakes.hpp"

#include <aa/consumer/gpu/LayoutAllowlist.hpp>
#include <aa/consumer/gpu/PlatformProbe.hpp>
#include <aa/consumer/gpu/QualificationAllowlist.hpp>

#include <gtest/gtest.h>

#include <dlfcn.h>
#include <link.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <tuple>

namespace aa::consumer::gpu {
namespace {

using test::test_entry;
using test::test_platform;
using test::test_pool;

LayoutQuery query_1080p() {
    LayoutQuery query;
    query.platform = test_platform();
    query.codec = protocol::VideoCodec::h264;
    query.bit_depth = 8;
    query.coded_width = 1920;
    query.coded_height = 1088;
    return query;
}

LayoutEntry entry_on_test_platform(EntryStatus status = EntryStatus::approved) {
    auto entry = test_entry();
    entry.fingerprint = test_platform().canonical();
    entry.status = status;
    return entry;
}

Refusal unqualified(const char* cause) { return Refusal{GpuRefusal::layout_unqualified, cause}; }

// ---- The shipped, owner-approved entries (#85, approved 2026-12-04) --------

struct ShippedRow {
    protocol::VideoCodec codec;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t pitch;
    std::uint64_t plane1_offset;
    std::uint64_t allocation;
    std::uint32_t reserve;
};

// Measured by the probe runs on #299 (probefix-9/-10/-11) for every row:
// pitch, plane-1 offset, allocation size and MIN_BUFFERS_FOR_CAPTURE.
constexpr ShippedRow kShippedRows[] = {
    {protocol::VideoCodec::h264, 800, 480, 800, 442368, 679936, 5},
    {protocol::VideoCodec::h264, 1280, 720, 1280, 983040, 1474560, 5},
    {protocol::VideoCodec::h264, 1920, 1088, 1920, 2211840, 3440640, 5},
    {protocol::VideoCodec::h264, 2560, 1440, 2560, 3932160, 5898240, 5},
    {protocol::VideoCodec::h265, 800, 480, 800, 442368, 679936, 7},
    {protocol::VideoCodec::h265, 1280, 720, 1280, 983040, 1474560, 7},
    {protocol::VideoCodec::h265, 1920, 1088, 1920, 2211840, 3440640, 7},
    {protocol::VideoCodec::h265, 2560, 1440, 2560, 3932160, 5898240, 7},
};

LayoutQuery shipped_query(protocol::VideoCodec codec, std::uint32_t width, std::uint32_t height) {
    LayoutQuery query;
    query.platform = test::shipped_platform();
    query.codec = codec;
    query.bit_depth = 8;
    query.coded_width = width;
    query.coded_height = height;
    return query;
}

TEST(GpuAllowlist, ShippedEntriesAreApprovedUniqueAndWellFormed) {
    const auto& entries = LayoutAllowlist::shipped().entries();
    ASSERT_EQ(entries.size(), std::size(kShippedRows));
    std::set<std::tuple<int, std::uint32_t, std::uint32_t>> keys;
    for (const auto& entry : entries) {
        EXPECT_EQ(entry.status, EntryStatus::approved);
        EXPECT_EQ(entry.l4t_release, "R39.2.2");
        EXPECT_EQ(entry.multimedia_version, "39.2.2-20261112230500");
        EXPECT_EQ(entry.fingerprint, test::shipped_platform().canonical());
        EXPECT_EQ(entry.route, DecoderRoute::v4l2);
        EXPECT_EQ(entry.bit_depth, 8);
        EXPECT_EQ(entry.fourcc, kFourccNv12);
        EXPECT_EQ(entry.modifier, 0x0300000000606014ULL);
        EXPECT_EQ(entry.plane_count, 2);
        EXPECT_EQ(entry.distinct_fds, 1);
        EXPECT_TRUE(entry.allocation_size_exact);
        EXPECT_NE(entry.evidence.find("#85"), std::string::npos);
        // One coded size per entry, no overlap with another.
        EXPECT_EQ(entry.min_coded_width, entry.max_coded_width);
        EXPECT_EQ(entry.min_coded_height, entry.max_coded_height);
        EXPECT_TRUE(keys.emplace(static_cast<int>(entry.codec), entry.min_coded_width, entry.min_coded_height).second)
            << entry.min_coded_width << 'x' << entry.min_coded_height;
    }
    for (const auto& row : kShippedRows) {
        const auto lookup = LayoutAllowlist::shipped().find(shipped_query(row.codec, row.width, row.height));
        ASSERT_TRUE(lookup.layout) << row.width << 'x' << row.height << ' ' << describe(*lookup.refusal);
        EXPECT_EQ(lookup.layout->status, EntryStatus::approved);
        EXPECT_EQ(lookup.layout->modifier, 0x0300000000606014ULL);
        EXPECT_EQ(lookup.layout->pitch, row.pitch) << row.width << 'x' << row.height;
        EXPECT_EQ(lookup.layout->plane1_offset, row.plane1_offset) << row.width << 'x' << row.height;
        EXPECT_EQ(lookup.layout->min_allocation_size, row.allocation) << row.width << 'x' << row.height;
        EXPECT_TRUE(lookup.layout->allocation_size_exact);
        EXPECT_EQ(lookup.layout->progress_reserve, row.reserve);
    }
}

TEST(GpuAllowlist, ShippedEntriesMatchTheQualificationFile) {
    // The provisional file every qualification run used (verbatim copy).
    const auto file = load_qualification_allowlist(AA_GPU_TEST_QUALIFICATION_FILE);
    ASSERT_TRUE(file.error.empty()) << file.error;
    const auto& shipped = LayoutAllowlist::shipped().entries();
    ASSERT_EQ(file.entries.size(), shipped.size());
    for (const auto& measured : file.entries) {
        EXPECT_EQ(measured.status, EntryStatus::provisional); // a file never grants approval
        const auto match = std::find_if(shipped.begin(), shipped.end(), [&](const LayoutEntry& entry) {
            return entry.codec == measured.codec && entry.min_coded_width == measured.min_coded_width
                && entry.min_coded_height == measured.min_coded_height;
        });
        ASSERT_NE(match, shipped.end()) << measured.min_coded_width << 'x' << measured.min_coded_height;
        const LayoutEntry& entry = *match;
        EXPECT_EQ(entry.l4t_release, measured.l4t_release);
        EXPECT_EQ(entry.multimedia_version, measured.multimedia_version);
        EXPECT_EQ(entry.route, measured.route);
        EXPECT_EQ(entry.bit_depth, measured.bit_depth);
        EXPECT_EQ(entry.max_coded_width, measured.max_coded_width);
        EXPECT_EQ(entry.max_coded_height, measured.max_coded_height);
        // The runs recorded the fingerprint before the module and decoder
        // library were bound; the shipped one extends it with the values of
        // the same Orin Nano.
        EXPECT_EQ(entry.fingerprint,
                  measured.fingerprint + ";module=nvidia,p3768-0000+p3767-0005-super"
                      ";decoder_library=/usr/lib/aarch64-linux-gnu/nvidia/libnvv4l2.so"
                      ";decoder_library_digest=fnv1a64:0c5c49c53c25f139:1092504");
        EXPECT_EQ(entry.fourcc, measured.fourcc);
        EXPECT_EQ(entry.modifier, measured.modifier);
        EXPECT_EQ(entry.plane_count, measured.plane_count);
        EXPECT_EQ(entry.distinct_fds, measured.distinct_fds);
        EXPECT_EQ(entry.pitch_alignment, measured.pitch_alignment);
        EXPECT_EQ(entry.plane1_row_alignment, measured.plane1_row_alignment);
        EXPECT_EQ(entry.chroma_row_alignment, measured.chroma_row_alignment);
        EXPECT_EQ(entry.allocation_alignment, measured.allocation_alignment);
        EXPECT_EQ(entry.allocation_size_exact, measured.allocation_size_exact);
        EXPECT_EQ(entry.fixed_plane1_offset, measured.fixed_plane1_offset);
        EXPECT_EQ(entry.fixed_allocation_size, measured.fixed_allocation_size);
        EXPECT_EQ(entry.progress_reserve, measured.progress_reserve);
    }
}

TEST(GpuAllowlist, TheShippedAllowlistStillRefusesOtherPlatformsAndClasses) {
    const auto& shipped = LayoutAllowlist::shipped();
    const auto query = shipped_query(protocol::VideoCodec::h264, 1280, 720);
    ASSERT_TRUE(shipped.find(query).layout);
    // Another L4T, kernel, EGL or library build.
    for (int field = 0; field < 5; ++field) {
        auto changed = query;
        switch (field) {
        case 0: changed.platform.kernel_release = "6.8.12-1030-tegra"; break;
        case 1: changed.platform.egl_version = "1.4"; break;
        case 2: changed.platform.packages.emplace_back("libv4l-0", "1.26.1"); break;
        case 3:
            for (auto& [name, version] : changed.platform.packages) {
                if (name == "nvidia-l4t-core") {
                    version = "39.2.2-20261201000000";
                }
            }
            break;
        default: changed.platform.egl_vendor = "Mesa"; break;
        }
        EXPECT_EQ(shipped.find(changed).refusal, unqualified("fingerprint_changed")) << field;
        EXPECT_EQ(shipped.find_for_qualification_harness(changed).refusal, unqualified("fingerprint_changed"))
            << field;
    }
    // Another Jetson module (an Orin NX), or another decoder library build or
    // path, on the same software versions; or an identity that is missing.
    for (int field = 0; field < 6; ++field) {
        auto changed = query;
        switch (field) {
        case 0: changed.platform.module = "nvidia,p3768-0000+p3767-0000"; break;
        case 1: changed.platform.module.clear(); break;
        case 2: changed.platform.decoder_library_digest = "fnv1a64:0c5c49c53c25f13a:1092504"; break;
        case 3: changed.platform.decoder_library_digest.clear(); break;
        case 4: changed.platform.decoder_library = "/usr/lib/aarch64-linux-gnu/libv4l2.so.0.0.0"; break;
        default: changed.platform.decoder_library.clear(); break;
        }
        EXPECT_EQ(shipped.find(changed).refusal, unqualified("fingerprint_changed")) << field;
        EXPECT_EQ(shipped.find_for_qualification_harness(changed).refusal, unqualified("fingerprint_changed"))
            << field;
    }
    auto release = query;
    release.platform.l4t_release = "R39.2.3";
    EXPECT_EQ(shipped.find(release).refusal, unqualified("platform_unlisted"));
    // Classes the owner did not approve.
    EXPECT_EQ(shipped.find(shipped_query(protocol::VideoCodec::h264, 720, 1280)).refusal,
              unqualified("unknown_configuration"));
    EXPECT_EQ(shipped.find(shipped_query(protocol::VideoCodec::h264, 3840, 2160)).refusal,
              unqualified("unknown_configuration"));
    EXPECT_EQ(shipped.find(shipped_query(protocol::VideoCodec::vp9, 1280, 720)).refusal,
              unqualified("unknown_configuration"));
    auto ten_bit = shipped_query(protocol::VideoCodec::h265, 1920, 1088);
    ten_bit.bit_depth = 10;
    EXPECT_EQ(shipped.find(ten_bit).refusal, unqualified("unknown_configuration"));
}

TEST(GpuAllowlist, ApprovedEntryDerivesTheRecordedShape) {
    const LayoutAllowlist allowlist{{entry_on_test_platform()}};
    const auto lookup = allowlist.find(query_1080p());
    ASSERT_TRUE(lookup.layout) << describe(*lookup.refusal);
    EXPECT_EQ(lookup.layout->pitch, 1920U);
    EXPECT_EQ(lookup.layout->plane1_offset, 2211840U); // E3's 1080p plane-1 offset
    EXPECT_EQ(lookup.layout->min_allocation_size, 3317760U);
    EXPECT_EQ(lookup.layout->modifier, test_entry().modifier);
}

TEST(GpuAllowlist, ProvisionalEntriesAreRefusedOutsideTheHarness) {
    const LayoutAllowlist allowlist{{entry_on_test_platform(EntryStatus::provisional)}};
    EXPECT_EQ(allowlist.find(query_1080p()).refusal, unqualified("entry_not_approved"));
    EXPECT_TRUE(allowlist.find_for_qualification_harness(query_1080p()).layout);
}

TEST(GpuAllowlist, AnyFingerprintChangeRefuses) {
    const LayoutAllowlist allowlist{{entry_on_test_platform()}};
    for (int field = 0; field < 7; ++field) {
        auto query = query_1080p();
        switch (field) {
        case 0: query.platform.kernel_release = "6.8.12-other"; break;
        case 1: query.platform.egl_vendor = "Other"; break;
        case 2: query.platform.egl_version = "1.4"; break;
        case 3: query.platform.module = "test,other-module"; break;
        case 4: query.platform.decoder_library = "/other/libnvv4l2.so"; break;
        case 5: query.platform.decoder_library_digest = "fnv1a64:0000000000000001:1"; break;
        default: query.platform.packages.emplace_back("libv4l-0", "1.26.2"); break;
        }
        EXPECT_EQ(allowlist.find(query).refusal, unqualified("fingerprint_changed")) << field;
    }
}

// An entry recorded with an empty module or library identity never admits a
// platform that reports none: missing is refused, not matched.
TEST(GpuAllowlist, AMissingModuleOrLibraryIdentityIsRefusedEvenWhenTheEntryMatches) {
    for (int field = 0; field < 3; ++field) {
        auto platform = test_platform();
        switch (field) {
        case 0: platform.module.clear(); break;
        case 1: platform.decoder_library.clear(); break;
        default: platform.decoder_library_digest.clear(); break;
        }
        auto entry = entry_on_test_platform();
        entry.fingerprint = platform.canonical();
        const LayoutAllowlist allowlist{{entry}};
        auto query = query_1080p();
        query.platform = platform;
        EXPECT_EQ(allowlist.find(query).refusal, unqualified("fingerprint_changed")) << field;
        EXPECT_EQ(allowlist.find_for_qualification_harness(query).refusal, unqualified("fingerprint_changed"))
            << field;
    }
}

TEST(GpuAllowlist, KeyMismatchesAreRefusedWithTheirCause) {
    const LayoutAllowlist allowlist{{entry_on_test_platform()}};
    auto query = query_1080p();
    query.codec = protocol::VideoCodec::h265;
    EXPECT_EQ(allowlist.find(query).refusal, unqualified("unknown_configuration"));
    query = query_1080p();
    query.bit_depth = 10;
    EXPECT_EQ(allowlist.find(query).refusal, unqualified("unknown_configuration"));
    query = query_1080p();
    query.coded_width = 2560;
    query.coded_height = 1440;
    EXPECT_EQ(allowlist.find(query).refusal, unqualified("unknown_configuration"));
    query = query_1080p();
    query.platform.l4t_release = "R39.2.3";
    EXPECT_EQ(allowlist.find(query).refusal, unqualified("platform_unlisted"));
    query = query_1080p();
    query.platform.packages = {{"nvidia-l4t-multimedia", "39.2.3"}};
    EXPECT_EQ(allowlist.find(query).refusal, unqualified("platform_unlisted"));
    query = query_1080p();
    query.platform.packages.clear();
    EXPECT_EQ(allowlist.find(query).refusal, unqualified("platform_unlisted"));
}

TEST(GpuAllowlist, NeverGuessesBetweenTwoEntries) {
    auto other = entry_on_test_platform();
    other.modifier = 1;
    const LayoutAllowlist allowlist{{entry_on_test_platform(), other}};
    EXPECT_EQ(allowlist.find(query_1080p()).refusal, unqualified("ambiguous_entries"));
}

TEST(GpuAllowlist, EntriesThatCannotDeriveAreRefused) {
    for (int field = 0; field < 4; ++field) {
        auto entry = entry_on_test_platform();
        switch (field) {
        case 0: entry.pitch_alignment = 0; break;
        case 1: entry.modifier = kModifierInvalid; break;
        case 2: entry.distinct_fds = 2; break;
        default: entry.fourcc = kFourccP010; break; // 8-bit P010
        }
        const LayoutAllowlist allowlist{{entry}};
        EXPECT_EQ(allowlist.find(query_1080p()).refusal, unqualified("derivation_invalid")) << field;
    }
}

LayoutEntry approved_entry() { return entry_on_test_platform(); }

DerivedLayout layout_1080p() {
    const auto layout = derive_layout(approved_entry(), 1920, 1088);
    EXPECT_TRUE(layout);
    return *layout;
}

TEST(GpuPoolCheck, MatchingPoolQualifiesEveryBuffer) {
    const auto check = check_pool(layout_1080p(), test_pool(8));
    ASSERT_FALSE(check.refusal) << describe(*check.refusal);
    ASSERT_EQ(check.buffers.size(), 8U);
    std::set<std::uint64_t> ids;
    for (const auto& buffer : check.buffers) {
        const GpuFrame& frame = buffer.layout;
        EXPECT_EQ(frame.planes[0].fd, frame.planes[1].fd);
        EXPECT_EQ(frame.planes[0].allocation_id, frame.planes[1].allocation_id);
        EXPECT_NE(frame.planes[0].allocation_id, 0U);
        EXPECT_NE(frame.planes[0].allocation_id, static_cast<std::uint64_t>(frame.planes[0].fd));
        EXPECT_EQ(frame.planes[1].offset, 2211840U);
        EXPECT_EQ(frame.planes[0].pitch, 1920U);
        EXPECT_EQ(frame.layout_source, LayoutSource::qualified);
        EXPECT_EQ(frame.visible, (Rect{0, 0, 1920, 1080}));
        EXPECT_EQ(buffer.distinct_fds.size(), 1U);
        ids.insert(frame.planes[0].allocation_id);
    }
    EXPECT_EQ(ids.size(), 8U);
}

// Review P2-4: approval survives derivation and the pool check.
TEST(GpuPoolCheck, CarriesTheEntryStatus) {
    const LayoutAllowlist provisional{{entry_on_test_platform(EntryStatus::provisional)}};
    const auto harness = provisional.find_for_qualification_harness(query_1080p());
    ASSERT_TRUE(harness.layout);
    EXPECT_EQ(check_pool(*harness.layout, test_pool(8)).status, EntryStatus::provisional);
    const LayoutAllowlist approved{{entry_on_test_platform()}};
    EXPECT_EQ(check_pool(*approved.find(query_1080p()).layout, test_pool(8)).status, EntryStatus::approved);
}

// Review P3-10: one fd names one allocation across the pool.
TEST(GpuPoolCheck, RefusesAnFdNamingTwoAllocations) {
    auto pool = test_pool(8);
    for (auto& plane : pool.buffers[3].planes) {
        plane.fd = pool.buffers[2].planes[0].fd; // same fd, different inode
    }
    EXPECT_EQ(check_pool(layout_1080p(), pool).refusal, unqualified("pool_check:fd_identity"));
    pool = test_pool(8);
    pool.buffers[1].planes[1].inode = 777; // same fd within a buffer, two inodes
    EXPECT_EQ(check_pool(layout_1080p(), pool).refusal, unqualified("pool_check:fd_identity"));
}

TEST(GpuPoolCheck, ReportedPitchIsNeverTrusted) {
    auto pool = test_pool(8);
    for (auto& buffer : pool.buffers) {
        for (auto& plane : buffer.planes) {
            plane.reported_pitch = 960;
        }
    }
    const auto check = check_pool(layout_1080p(), pool);
    ASSERT_FALSE(check.refusal);
    EXPECT_EQ(check.buffers[0].layout.planes[1].pitch, 1920U);
}

TEST(GpuPoolCheck, EachMismatchIsATypedRefusal) {
    const auto expect_cause = [](ObservedPool pool, const char* cause) {
        const auto check = check_pool(layout_1080p(), pool);
        EXPECT_EQ(check.refusal, unqualified(cause)) << cause;
        EXPECT_TRUE(check.buffers.empty()) << cause;
    };
    auto pool = test_pool(8);
    pool.buffers[3].planes.pop_back();
    expect_cause(pool, "pool_check:plane_count");
    pool = test_pool(8);
    pool.buffers[2].planes[1].inode = 999999;
    pool.buffers[2].planes[1].fd = 999; // its own fd: two allocations in one buffer
    expect_cause(pool, "pool_check:distinct_allocations");
    pool = test_pool(8);
    pool.buffers[1].planes[1].reported_offset = 1920 * 1088;
    expect_cause(pool, "pool_check:plane1_offset");
    pool = test_pool(8);
    pool.buffers[1].planes[0].reported_offset = 4096;
    expect_cause(pool, "pool_check:plane0_offset");
    pool = test_pool(8);
    for (auto& plane : pool.buffers[5].planes) {
        plane.allocation_size = 3317760 - 4096;
    }
    expect_cause(pool, "pool_check:allocation_size");
    pool = test_pool(8);
    pool.buffers[7].planes[0].inode = pool.buffers[0].planes[0].inode;
    pool.buffers[7].planes[1].inode = pool.buffers[0].planes[0].inode;
    expect_cause(pool, "pool_check:aliased_buffers");
    expect_cause(test_pool(6), "pool_check:budget"); // reserve 4 + 3 credits
    pool = test_pool(8);
    pool.fourcc = kFourccP010;
    expect_cause(pool, "pool_check:fourcc");
    pool = test_pool(8);
    pool.coded_height = 1080;
    expect_cause(pool, "pool_check:coded_size");
    pool = test_pool(8);
    pool.buffers[4].index = 2;
    expect_cause(pool, "pool_check:index");
    expect_cause(ObservedPool{kFourccNv12, 1920, 1088, Rect{0, 0, 1920, 1080}, 0, {}}, "pool_check:empty");
}

TEST(GpuPoolCheck, ExactAllocationSizeWhenTheEntrySaysSo) {
    auto entry = approved_entry();
    entry.allocation_size_exact = true;
    const auto layout = derive_layout(entry, 1920, 1088);
    ASSERT_TRUE(layout);
    auto pool = test_pool(8);
    EXPECT_FALSE(check_pool(*layout, pool).refusal);
    for (auto& plane : pool.buffers[0].planes) {
        plane.allocation_size += 4096;
    }
    EXPECT_EQ(check_pool(*layout, pool).refusal, unqualified("pool_check:allocation_size"));
}

TEST(GpuPoolCheck, CropOriginIsCropUnsupported) {
    auto pool = test_pool(8);
    pool.visible = Rect{0, 8, 1920, 1080};
    EXPECT_EQ(check_pool(layout_1080p(), pool).refusal, (Refusal{GpuRefusal::crop_unsupported, "crop_origin"}));
}

TEST(GpuIdentities, MonotonicAndNeverReused) {
    const auto a = next_allocation_id();
    const auto b = next_allocation_id();
    EXPECT_GT(b, a);
    EXPECT_GT(next_capture_generation(), 0U);
    const auto s1 = next_stream_id();
    EXPECT_GT(next_stream_id(), s1);
}

TEST(GpuIdentities, ImportCacheKeysIgnoreFdNumbers) {
    const ImportCacheKey old_pool{1, 10, 100};
    const ImportCacheKey new_pool{1, 11, 101}; // same fd number may be reused after REQBUFS
    EXPECT_NE(old_pool, new_pool);
    const ImportCacheKeyHash hash;
    EXPECT_EQ(hash(old_pool), hash(ImportCacheKey{1, 10, 100}));
    EXPECT_NE(hash(old_pool), hash(new_pool));
}

TEST(GpuFingerprint, CanonicalFormSortsPackages) {
    auto a = test_platform();
    auto b = test_platform();
    std::swap(b.packages[0], b.packages[1]);
    EXPECT_EQ(a.canonical(), b.canonical());
    EXPECT_EQ(a.canonical(),
              "l4t=R39.2.2;kernel=6.8.12-test;egl_vendor=Test Vendor;egl_version=1.5 test;"
              "pkg:nvidia-l4t-core=39.2.2-test;pkg:nvidia-l4t-multimedia=39.2.2-test;module=test,module;"
              "decoder_library=/test/libnvv4l2.so;decoder_library_digest=fnv1a64:0000000000000000:1");
}

TEST(GpuFingerprint, ModuleIsTheFirstDeviceTreeCompatibleEntry) {
    using namespace std::string_view_literals;
    EXPECT_EQ(parse_device_tree_module("nvidia,p3768-0000+p3767-0005-super\0nvidia,p3767-0005\0nvidia,tegra234\0"sv),
              "nvidia,p3768-0000+p3767-0005-super");
    EXPECT_EQ(parse_device_tree_module("nvidia,p3767-0000\0"sv), "nvidia,p3767-0000");
    EXPECT_EQ(parse_device_tree_module(""sv), "");
    EXPECT_EQ(parse_device_tree_module("\0nvidia,tegra234\0"sv), "");
}

TEST(GpuFingerprint, ContentDigestIsFnv1a64AndSize) {
    EXPECT_EQ(content_digest(""), "fnv1a64:cbf29ce484222325:0");
    EXPECT_EQ(content_digest("a"), "fnv1a64:af63dc4c8601ec8c:1");
    EXPECT_NE(content_digest("ab"), content_digest("ba"));
}

TEST(GpuFingerprint, ParsesL4tReleaseOrNothing) {
    EXPECT_EQ(parse_l4t_release("# R39 (release), REVISION: 2.2, GCID: 48648412, BOARD: generic, EABI: aarch64\n"),
              "R39.2.2");
    EXPECT_EQ(parse_l4t_release("# R36 (release), REVISION: 4.3, GCID: 1, BOARD: generic"), "R36.4.3");
    EXPECT_FALSE(parse_l4t_release(""));
    EXPECT_FALSE(parse_l4t_release("R39 REVISION: 2.2"));
    EXPECT_FALSE(parse_l4t_release("# R39 (release), GCID: 1"));
    EXPECT_FALSE(parse_l4t_release("# Rx (release), REVISION: 2.2"));
}

TEST(GpuFingerprint, DpkgVersionsOfInstalledPackagesOnly) {
    const std::string status =
        "Package: nvidia-l4t-multimedia\nStatus: install ok installed\nVersion: 39.2.2-20251201\n\n"
        "Package: nvidia-l4t-core\nStatus: deinstall ok config-files\nVersion: 39.2.1\n\n"
        "Package: unrelated\nStatus: install ok installed\nVersion: 1\n\n"
        "Package: libv4l-0\nVersion: 1.26.1-4\nStatus: install ok installed\n";
    const auto versions = parse_dpkg_versions(status, fingerprint_packages());
    ASSERT_EQ(versions.size(), 2U);
    EXPECT_EQ(versions[0], (std::pair<std::string, std::string>{"libv4l-0", "1.26.1-4"}));
    EXPECT_EQ(versions[1], (std::pair<std::string, std::string>{"nvidia-l4t-multimedia", "39.2.2-20251201"}));
}

class TempFile final {
public:
    explicit TempFile(const std::string& content) {
        const char* base = std::getenv("TMPDIR");
        path_ = std::string{base != nullptr ? base : "/tmp"} + "/aa-gpu-fp-XXXXXX";
        const int fd = ::mkstemp(path_.data());
        EXPECT_GE(fd, 0);
        ::close(fd);
        std::ofstream{path_} << content;
    }
    ~TempFile() { ::unlink(path_.c_str()); }
    [[nodiscard]] const std::string& path() const { return path_; }

private:
    std::string path_;
};

std::string file_bytes(const std::string& path) {
    std::ifstream stream{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
}

// A private directory for library copies, removed with everything in it.
class TempDir final {
public:
    TempDir() {
        const char* base = std::getenv("TMPDIR");
        path_ = std::string{base != nullptr ? base : "/tmp"} + "/aa-gpu-lib-XXXXXX";
        EXPECT_NE(::mkdtemp(path_.data()), nullptr);
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] std::string file(const std::string& name) const { return path_ + "/" + name; }

private:
    std::string path_;
};

// dlopen of `path` and the address the production loader hands the
// fingerprint (Libv4l2Device: the link map's dynamic section).
class LoadedLibrary final {
public:
    explicit LoadedLibrary(const std::string& path) : handle_{::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL)} {
        EXPECT_NE(handle_, nullptr) << ::dlerror();
        link_map* map = nullptr;
        if (handle_ != nullptr && ::dlinfo(handle_, RTLD_DI_LINKMAP, &map) == 0 && map != nullptr) {
            address_ = map->l_ld;
        }
    }
    ~LoadedLibrary() {
        if (handle_ != nullptr) {
            ::dlclose(handle_);
        }
    }
    LoadedLibrary(const LoadedLibrary&) = delete;
    LoadedLibrary& operator=(const LoadedLibrary&) = delete;
    [[nodiscard]] const void* address() const { return address_; }
    [[nodiscard]] int build() const {
        const auto build = reinterpret_cast<int (*)()>(::dlsym(handle_, "aa_digest_test_library_build"));
        return build != nullptr ? build() : 0;
    }

private:
    void* handle_;
    const void* address_{};
};

// Copy over `to` by rename, as dpkg installs a file: the old inode stays
// mapped, the path names a new one.
void replace_by_rename(const std::string& from, const std::string& to) {
    std::filesystem::copy_file(from, to + ".dpkg-new", std::filesystem::copy_options::overwrite_existing);
    std::filesystem::rename(to + ".dpkg-new", to);
}

TEST(GpuFingerprint, CollectsFromPublicSources) {
    const TempFile release{"# R39 (release), REVISION: 2.2, GCID: 48648412, BOARD: generic\n"};
    const TempFile status{"Package: nvidia-l4t-multimedia\nStatus: install ok installed\nVersion: 39.2.2-x\n"};
    FingerprintSources sources;
    sources.nv_tegra_release_path = release.path();
    sources.dpkg_status_path = status.path();
    sources.egl_vendor = "NVIDIA";
    sources.egl_version = "1.5";
    sources.kernel_release_override = "6.8.12-tegra";
    const TempFile compatible{std::string{"nvidia,p3768-0000+p3767-0005-super\0nvidia,tegra234\0", 51}};
    const TempDir directory;
    const auto library = directory.file("libdecoder.so");
    std::filesystem::copy_file(AA_GPU_TEST_DIGEST_LIBRARY_1, library);
    const LoadedLibrary loaded{library};
    sources.device_tree_compatible_path = compatible.path();
    sources.decoder_library = library;
    sources.decoder_library_address = loaded.address();
    const auto result = collect_platform_fingerprint(sources);
    ASSERT_TRUE(result.fingerprint) << describe(*result.refusal);
    EXPECT_EQ(result.fingerprint->l4t_release, "R39.2.2");
    EXPECT_EQ(result.fingerprint->package_version(kMultimediaPackage), "39.2.2-x");
    EXPECT_EQ(result.fingerprint->module, "nvidia,p3768-0000+p3767-0005-super");
    EXPECT_EQ(result.fingerprint->decoder_library, library);
    EXPECT_EQ(result.fingerprint->decoder_library_digest, content_digest(file_bytes(library)));

    // Unreadable module or library: recorded empty, which the allowlist refuses.
    auto unknown = sources;
    unknown.device_tree_compatible_path = compatible.path() + ".absent";
    unknown.decoder_library = library + ".absent";
    const auto partial = collect_platform_fingerprint(unknown);
    ASSERT_TRUE(partial.fingerprint);
    EXPECT_TRUE(partial.fingerprint->module.empty());
    EXPECT_TRUE(partial.fingerprint->decoder_library.empty());
    EXPECT_TRUE(partial.fingerprint->decoder_library_digest.empty());
    // A library file the process never loaded, or no mapping address.
    const TempFile unloaded{"library bytes"};
    auto not_mapped = sources;
    not_mapped.decoder_library = unloaded.path();
    const auto other_file = collect_platform_fingerprint(not_mapped);
    ASSERT_TRUE(other_file.fingerprint);
    EXPECT_TRUE(other_file.fingerprint->decoder_library_digest.empty());
    auto no_address = sources;
    no_address.decoder_library_address = nullptr;
    const auto unaddressed = collect_platform_fingerprint(no_address);
    ASSERT_TRUE(unaddressed.fingerprint);
    EXPECT_TRUE(unaddressed.fingerprint->decoder_library_digest.empty());

    sources.kernel_release_override.reset();
    EXPECT_TRUE(collect_platform_fingerprint(sources).fingerprint); // real uname

    auto missing = sources;
    missing.nv_tegra_release_path = release.path() + ".absent";
    EXPECT_EQ(collect_platform_fingerprint(missing).refusal,
              (Refusal{GpuRefusal::runtime_missing, "l4t_release_unreadable"}));
    auto no_egl = sources;
    no_egl.egl_vendor.clear();
    EXPECT_EQ(collect_platform_fingerprint(no_egl).refusal,
              (Refusal{GpuRefusal::runtime_missing, "egl_identity_missing"}));
    const TempFile no_multimedia{"Package: libv4l-0\nStatus: install ok installed\nVersion: 1\n"};
    auto bare = sources;
    bare.dpkg_status_path = no_multimedia.path();
    EXPECT_EQ(collect_platform_fingerprint(bare).refusal,
              (Refusal{GpuRefusal::runtime_missing, "multimedia_package_missing"}));
}


// The library identity is of the code the process runs. Fingerprints of a
// decoder library loaded from `path` through `loaded`.
FingerprintResult fingerprint_with_library(const std::string& path, const LoadedLibrary& loaded) {
    static const TempFile release{"# R39 (release), REVISION: 2.2, GCID: 48648412, BOARD: generic\n"};
    static const TempFile status{"Package: nvidia-l4t-multimedia\nStatus: install ok installed\nVersion: 39.2.2-x\n"};
    FingerprintSources sources;
    sources.nv_tegra_release_path = release.path();
    sources.dpkg_status_path = status.path();
    sources.egl_vendor = "NVIDIA";
    sources.egl_version = "1.5";
    sources.kernel_release_override = "6.8.12-tegra";
    sources.decoder_library = path;
    sources.decoder_library_address = loaded.address();
    return collect_platform_fingerprint(sources);
}

// An allowlist whose one approved entry was recorded on `recorded`.
LayoutLookup look_up_on(const PlatformFingerprint& recorded, const PlatformFingerprint& running) {
    auto entry = entry_on_test_platform();
    entry.fingerprint = recorded.canonical();
    entry.multimedia_version = recorded.package_version(kMultimediaPackage);
    const LayoutAllowlist allowlist{{entry}};
    auto query = query_1080p();
    query.platform = running;
    return allowlist.find(query);
}

TEST(GpuFingerprint, AnUnchangedLoadedLibraryIsIdentifiedByItsMappedFile) {
    const TempDir directory;
    const auto path = directory.file("libnvv4l2.so");
    std::filesystem::copy_file(AA_GPU_TEST_DIGEST_LIBRARY_1, path);
    const LoadedLibrary loaded{path};
    ASSERT_EQ(loaded.build(), 1);
    const auto result = fingerprint_with_library(path, loaded);
    ASSERT_TRUE(result.fingerprint) << describe(*result.refusal);
    EXPECT_EQ(result.fingerprint->decoder_library, path);
    EXPECT_EQ(result.fingerprint->decoder_library_digest, content_digest(file_bytes(AA_GPU_TEST_DIGEST_LIBRARY_1)));
    auto platform = *result.fingerprint;
    platform.module = "test,module";
    EXPECT_TRUE(look_up_on(platform, platform).layout);
}

// A package upgrade or rollback after dlopen: the path now holds another
// build while the process still runs the old one. Hashing the path would
// describe code that is not running; the identity is refused instead.
TEST(GpuFingerprint, ALibraryReplacedAfterLoadHasNoIdentityAndIsRefused) {
    const TempDir directory;
    const auto path = directory.file("libnvv4l2.so");
    std::filesystem::copy_file(AA_GPU_TEST_DIGEST_LIBRARY_1, path);
    const LoadedLibrary loaded{path};
    ASSERT_EQ(loaded.build(), 1);
    auto before = fingerprint_with_library(path, loaded);
    ASSERT_TRUE(before.fingerprint);
    ASSERT_FALSE(before.fingerprint->decoder_library_digest.empty());
    before.fingerprint->module = "test,module";

    replace_by_rename(AA_GPU_TEST_DIGEST_LIBRARY_2, path);
    ASSERT_EQ(loaded.build(), 1); // still the old code
    auto after = fingerprint_with_library(path, loaded);
    ASSERT_TRUE(after.fingerprint);
    EXPECT_TRUE(after.fingerprint->decoder_library.empty());
    EXPECT_TRUE(after.fingerprint->decoder_library_digest.empty());
    after.fingerprint->module = "test,module";
    EXPECT_EQ(look_up_on(*before.fingerprint, *after.fingerprint).refusal, unqualified("fingerprint_changed"));

    // Nor is the file now at the path admitted: an entry recorded for build 2
    // (what hashing the path would report) does not match a process running
    // build 1.
    auto replacement = *before.fingerprint;
    replacement.decoder_library_digest = content_digest(file_bytes(path));
    ASSERT_EQ(replacement.decoder_library_digest, content_digest(file_bytes(AA_GPU_TEST_DIGEST_LIBRARY_2)));
    EXPECT_EQ(look_up_on(replacement, *after.fingerprint).refusal, unqualified("fingerprint_changed"));
}

// libv4l2.so.0 -> libnvv4l2.so style: a symlink that keeps pointing at the
// loaded file identifies it; one moved to another build after load does not.
TEST(GpuFingerprint, AStableSymlinkToTheLoadedLibraryIsIdentified) {
    const TempDir directory;
    const auto target = directory.file("libnvv4l2.so");
    const auto link = directory.file("libv4l2.so.0");
    std::filesystem::copy_file(AA_GPU_TEST_DIGEST_LIBRARY_1, target);
    std::filesystem::create_symlink("libnvv4l2.so", link);
    const LoadedLibrary loaded{link};
    ASSERT_EQ(loaded.build(), 1);
    const auto through_link = fingerprint_with_library(link, loaded);
    ASSERT_TRUE(through_link.fingerprint);
    EXPECT_EQ(through_link.fingerprint->decoder_library, link);
    EXPECT_EQ(through_link.fingerprint->decoder_library_digest,
              content_digest(file_bytes(AA_GPU_TEST_DIGEST_LIBRARY_1)));
    const auto resolved = fingerprint_with_library(target, loaded);
    ASSERT_TRUE(resolved.fingerprint);
    EXPECT_EQ(resolved.fingerprint->decoder_library_digest, through_link.fingerprint->decoder_library_digest);

    const auto other = directory.file("libnvv4l2-other.so");
    std::filesystem::copy_file(AA_GPU_TEST_DIGEST_LIBRARY_2, other);
    std::filesystem::remove(link);
    std::filesystem::create_symlink("libnvv4l2-other.so", link);
    const auto moved = fingerprint_with_library(link, loaded);
    ASSERT_TRUE(moved.fingerprint);
    EXPECT_TRUE(moved.fingerprint->decoder_library_digest.empty());
}

} // namespace
} // namespace aa::consumer::gpu
