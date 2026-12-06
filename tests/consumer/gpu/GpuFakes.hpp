// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/FrameLease.hpp>
#include <aa/consumer/gpu/LayoutAllowlist.hpp>

#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace aa::consumer::gpu::test {

// Records every backend call so tests observe the actual requeue (§16 gate 3).
class FakeBackend final : public PoolBackend {
public:
    void requeue(std::uint32_t buffer_index) override {
        const std::lock_guard lock{mutex};
        requeued.push_back(buffer_index);
    }
    void close_fd(int fd) override {
        const std::lock_guard lock{mutex};
        closed.push_back(fd);
    }
    std::size_t requeues_of(std::uint32_t index) {
        const std::lock_guard lock{mutex};
        std::size_t count = 0;
        for (const auto value : requeued) {
            count += value == index ? 1U : 0U;
        }
        return count;
    }
    std::size_t total_requeues() {
        const std::lock_guard lock{mutex};
        return requeued.size();
    }

    std::mutex mutex;
    std::vector<std::uint32_t> requeued;
    std::vector<int> closed;
};

// Scripted fence statuses keyed by fd; unknown fds are pending.
class FakeFences final : public FenceProbe {
public:
    FenceStatus poll(int fd) override {
        const std::lock_guard lock{mutex};
        ++polls;
        const auto found = status.find(fd);
        if (found != status.end()) {
            return found->second;
        }
        struct stat info {};
        if (fstat(fd, &info) == 0 && signalled_files.count(info.st_ino) != 0) {
            return FenceStatus::signalled;
        }
        return FenceStatus::pending;
    }
    // Signals the file behind `fd`, so duplicates of it see it too.
    void signal_same_file(int fd) {
        struct stat info {};
        if (fstat(fd, &info) == 0) {
            const std::lock_guard lock{mutex};
            signalled_files.insert(info.st_ino);
        }
    }
    void set(int fd, FenceStatus value) {
        const std::lock_guard lock{mutex};
        status[fd] = value;
    }

    std::mutex mutex;
    std::map<int, FenceStatus> status;
    std::set<ino_t> signalled_files;
    unsigned polls{};
};

struct FakeClock final {
    std::shared_ptr<std::atomic<Clock::rep>> ticks{std::make_shared<std::atomic<Clock::rep>>(0)};
    [[nodiscard]] std::function<Clock::time_point()> fn() const {
        auto shared = ticks;
        return [shared] { return Clock::time_point{Clock::duration{shared->load()}}; };
    }
    void advance(std::chrono::milliseconds by) const {
        ticks->fetch_add(std::chrono::duration_cast<Clock::duration>(by).count());
    }
    [[nodiscard]] Clock::time_point now() const { return Clock::time_point{Clock::duration{ticks->load()}}; }
};

// A real fd the test owns, for SyncFd (which closes what it adopts).
inline int make_fd() {
    int fds[2]{-1, -1};
    if (::pipe(fds) != 0) {
        return -1;
    }
    ::close(fds[1]);
    return fds[0];
}

// The 1080p H.264 shape recorded in E3: pitch 1920, plane 1 at 2,211,840
// (1152 rows). These numbers are a TEST fixture, not an allowlist entry.
inline LayoutEntry test_entry() {
    LayoutEntry entry;
    entry.l4t_release = "R39.2.2";
    entry.multimedia_version = "39.2.2-test";
    entry.route = DecoderRoute::v4l2;
    entry.codec = protocol::VideoCodec::h264;
    entry.bit_depth = 8;
    entry.min_coded_width = 1281;
    entry.max_coded_width = 1920;
    entry.min_coded_height = 721;
    entry.max_coded_height = 1088;
    entry.fourcc = kFourccNv12;
    entry.modifier = 0x0123456789abcdefULL; // synthetic; not a real layout
    entry.plane_count = 2;
    entry.distinct_fds = 1;
    entry.pitch_alignment = 64;
    entry.plane1_row_alignment = 128;
    entry.chroma_row_alignment = 64;
    entry.allocation_alignment = 4096;
    entry.allocation_size_exact = false;
    entry.progress_reserve = 4;
    entry.status = EntryStatus::provisional;
    entry.evidence = "test fixture";
    return entry;
}

inline PlatformFingerprint test_platform() {
    PlatformFingerprint platform;
    platform.l4t_release = "R39.2.2";
    platform.packages = {{"nvidia-l4t-multimedia", "39.2.2-test"}, {"nvidia-l4t-core", "39.2.2-test"}};
    platform.kernel_release = "6.8.12-test";
    platform.egl_vendor = "Test Vendor";
    platform.egl_version = "1.5 test";
    platform.module = "test,module";
    platform.decoder_library = "/test/libnvv4l2.so";
    platform.decoder_library_digest = "fnv1a64:0000000000000000:1";
    return platform;
}

// The platform the shipped, owner-approved entries name (Orin Nano, L4T R39.2.2).
inline PlatformFingerprint shipped_platform() {
    PlatformFingerprint platform;
    platform.l4t_release = "R39.2.2";
    platform.packages = {{"libegl1", "1.7.0-1build1"},
                         {"nvidia-l4t-3d-core", "39.2.2-20261112230500"},
                         {"nvidia-l4t-core", "39.2.2-20261112230500"},
                         {"nvidia-l4t-gstreamer", "39.2.2-20261112230500"},
                         {"nvidia-l4t-kernel", "6.8.12-tegra-39.2.2-20261112230500"},
                         {"nvidia-l4t-multimedia", "39.2.2-20261112230500"},
                         {"nvidia-l4t-multimedia-openrm", "39.2.2-20261112230500"}};
    platform.kernel_release = "6.8.12-1029-tegra";
    platform.egl_vendor = "NVIDIA";
    platform.egl_version = "1.5";
    platform.module = "nvidia,p3768-0000+p3767-0005-super";
    platform.decoder_library = "/usr/lib/aarch64-linux-gnu/nvidia/libnvv4l2.so";
    platform.decoder_library_digest = "fnv1a64:0c5c49c53c25f139:1092504";
    return platform;
}

// An observed pool that matches test_entry() at 1920x1088.
inline ObservedPool test_pool(std::uint32_t buffers, int first_fd = 100, std::uint64_t first_inode = 5000) {
    ObservedPool pool;
    pool.fourcc = kFourccNv12;
    pool.coded_width = 1920;
    pool.coded_height = 1088;
    pool.visible = Rect{0, 0, 1920, 1080};
    pool.requested = buffers;
    for (std::uint32_t index = 0; index < buffers; ++index) {
        const int fd = first_fd + static_cast<int>(index);
        const std::uint64_t inode = first_inode + index;
        ObservedBuffer buffer;
        buffer.index = index;
        buffer.planes.push_back(ObservedPlane{fd, inode, 3317760, 0, 1920});
        buffer.planes.push_back(ObservedPlane{fd, inode, 3317760, 2211840, 1920});
        pool.buffers.push_back(buffer);
    }
    return pool;
}

} // namespace aa::consumer::gpu::test
