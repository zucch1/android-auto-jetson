// SPDX-License-Identifier: GPL-3.0-or-later
#include "GpuFakes.hpp"

#include <aa/consumer/gpu/LayoutAllowlist.hpp>
#include <aa/consumer/gpu/PlatformProbe.hpp>

#include <gtest/gtest.h>

#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <set>
#include <string>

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

TEST(GpuAllowlist, ShippedAllowlistIsEmptySoEveryLookupIsRefused) {
    EXPECT_TRUE(LayoutAllowlist::shipped().entries().empty());
    const auto lookup = LayoutAllowlist::shipped().find_for_qualification_harness(query_1080p());
    EXPECT_FALSE(lookup.layout);
    EXPECT_EQ(lookup.refusal, unqualified("unknown_configuration"));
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
    for (int field = 0; field < 4; ++field) {
        auto query = query_1080p();
        switch (field) {
        case 0: query.platform.kernel_release = "6.8.12-other"; break;
        case 1: query.platform.egl_vendor = "Other"; break;
        case 2: query.platform.egl_version = "1.4"; break;
        default: query.platform.packages.emplace_back("libv4l-0", "1.26.2"); break;
        }
        EXPECT_EQ(allowlist.find(query).refusal, unqualified("fingerprint_changed")) << field;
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
              "pkg:nvidia-l4t-core=39.2.2-test;pkg:nvidia-l4t-multimedia=39.2.2-test");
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

TEST(GpuFingerprint, CollectsFromPublicSources) {
    const TempFile release{"# R39 (release), REVISION: 2.2, GCID: 48648412, BOARD: generic\n"};
    const TempFile status{"Package: nvidia-l4t-multimedia\nStatus: install ok installed\nVersion: 39.2.2-x\n"};
    FingerprintSources sources;
    sources.nv_tegra_release_path = release.path();
    sources.dpkg_status_path = status.path();
    sources.egl_vendor = "NVIDIA";
    sources.egl_version = "1.5";
    sources.kernel_release_override = "6.8.12-tegra";
    const auto result = collect_platform_fingerprint(sources);
    ASSERT_TRUE(result.fingerprint) << describe(*result.refusal);
    EXPECT_EQ(result.fingerprint->l4t_release, "R39.2.2");
    EXPECT_EQ(result.fingerprint->package_version(kMultimediaPackage), "39.2.2-x");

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

} // namespace
} // namespace aa::consumer::gpu
