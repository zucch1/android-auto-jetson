// SPDX-License-Identifier: GPL-3.0-or-later
// Linux sync_file status through the public UAPI (linux/sync_file.h). No
// vendor header: route A's build inputs are public Linux interfaces only.
#include <aa/consumer/gpu/FrameLease.hpp>

#include <linux/sync_file.h>
#include <sys/ioctl.h>

#include <cerrno>

namespace aa::consumer::gpu {

namespace {

class SyncFileProbe final : public FenceProbe {
public:
    FenceStatus poll(int fd) override {
        if (fd < 0) {
            return FenceStatus::invalid;
        }
        // EINTR means "not yet" (§4): retry a bounded number of times, then
        // report pending so the caller polls again without blocking.
        for (int attempt = 0; attempt < 8; ++attempt) {
            sync_file_info info{};
            if (::ioctl(fd, SYNC_IOC_FILE_INFO, &info) == 0) {
                if (info.status > 0) {
                    return FenceStatus::signalled;
                }
                return info.status == 0 ? FenceStatus::pending : FenceStatus::error;
            }
            if (errno != EINTR && errno != EAGAIN) {
                return FenceStatus::invalid;
            }
        }
        return FenceStatus::pending;
    }
};

} // namespace

std::shared_ptr<FenceProbe> make_sync_file_probe() { return std::make_shared<SyncFileProbe>(); }

} // namespace aa::consumer::gpu
