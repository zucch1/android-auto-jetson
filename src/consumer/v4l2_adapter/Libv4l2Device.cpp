// SPDX-License-Identifier: GPL-3.0-or-later
// libv4l2's public API, loaded at run time (docs/gpu-video.md §15 route A).
#include <aa/consumer/gpu/V4l2Device.hpp>

#include <dlfcn.h>
#include <link.h>

#include <climits>
#include <cstdlib>

namespace aa::consumer::gpu {

namespace {

class Libv4l2Device final : public V4l2Device {
public:
    using Open = int (*)(const char*, int, ...);
    using Close = int (*)(int);
    using Ioctl = int (*)(int, unsigned long, ...);

    Libv4l2Device(Open open, Close close, Ioctl ioctl) : open_(open), close_(close), ioctl_(ioctl) {}
    int open(const char* path, int flags) override { return open_(path, flags); }
    int close(int fd) override { return close_(fd); }
    int ioctl(int fd, unsigned long request, void* argument) override { return ioctl_(fd, request, argument); }

private:
    const Open open_;
    const Close close_;
    const Ioctl ioctl_;
};

} // namespace

V4l2DeviceResult make_libv4l2_device() {
    V4l2DeviceResult result;
    // Never unloaded: NVIDIA's plugin keeps process-wide state.
    void* library = dlopen("libv4l2.so.0", RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
        result.refusal = Refusal{GpuRefusal::runtime_missing, "libv4l2"};
        return result;
    }
    link_map* map = nullptr;
    if (dlinfo(library, RTLD_DI_LINKMAP, &map) == 0 && map != nullptr && map->l_name != nullptr) {
        char resolved[PATH_MAX];
        // §15 "record the actual ... resolved libraries".
        result.library = realpath(map->l_name, resolved) != nullptr ? resolved : map->l_name;
        // Ties the fingerprint's library digest to the mapping, not the path.
        result.library_address = map->l_ld;
    }
    const auto open = reinterpret_cast<Libv4l2Device::Open>(dlsym(library, "v4l2_open"));
    const auto close = reinterpret_cast<Libv4l2Device::Close>(dlsym(library, "v4l2_close"));
    const auto ioctl = reinterpret_cast<Libv4l2Device::Ioctl>(dlsym(library, "v4l2_ioctl"));
    if (open == nullptr || close == nullptr || ioctl == nullptr) {
        result.refusal = Refusal{GpuRefusal::runtime_missing, "libv4l2_symbols"};
        return result;
    }
    result.device = std::make_shared<Libv4l2Device>(open, close, ioctl);
    return result;
}

} // namespace aa::consumer::gpu
