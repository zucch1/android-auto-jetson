// SPDX-License-Identifier: GPL-3.0-or-later
// A mock stateful V4L2 decoder behind V4l2Device, shaped like the L4T R39.2.2
// decoder as measured (#300 and PR 4b): nothing happens for a lone access unit
// until the next OUTPUT buffer, one picture is held until the next access unit
// or an empty OUTPUT buffer, CAPTURE never sets LAST by default, the flush
// raises EOS, and STREAMOFF/STREAMON without REQBUFS keeps the CAPTURE
// allocations. By default it refuses NVIDIA's input-mode controls (the
// fallback); with `accepts_input_mode` it takes them between S_FMT(OUTPUT) and
// REQBUFS(OUTPUT) only, and complete frames remove the hold. Sizes come
// from the SPS it is fed. CAPTURE exports are memfds, so identities are real.
#pragma once

#include <aa/consumer/gpu/Bitstream.hpp>
#include <aa/consumer/gpu/LayoutAllowlist.hpp>
#include <aa/consumer/gpu/V4l2Device.hpp>

#include <linux/videodev2.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace aa::consumer::gpu::test {

inline int mock_memfd(std::size_t size) {
    const int fd = memfd_create("mock-decoder", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, static_cast<off_t>(size)) != 0) {
        std::abort();
    }
    return fd;
}

struct MockKnobs {
    protocol::VideoCodec codec{protocol::VideoCodec::h264};
    std::uint32_t min_buffers{5};
    bool sets_last{false};
    bool source_change_after_restart{false};
    bool replace_allocation_after_restart{false};
    std::optional<std::uint64_t> drop_timestamp{}; // a stream picture never comes out
    int source_change_before_picture{-1};          // raised before this stream picture (0 first)
    bool output_error_on_stream{false};
    bool second_source_change{false};  // queued right behind the known IDR's
    unsigned stream_flush_again{0};    // EAGAIN this many times for a flush after the restart
    bool keep_stream_outputs{false};   // OUTPUT buffers of stream AUs never come back
    bool fail_querycap{false};
    bool fail_open{false};
    bool fail_close{false};
    bool accepts_input_mode{false}; // S_EXT_CTRLS of the two NVIDIA controls
    bool refuses_dpb{false};        // with accepts_input_mode: partial
    bool refuses_complete_frames{false}; // with accepts_input_mode: held, DPB control taken
    bool eos_before_source_change{false}; // the flush's EOS overtakes the open's SOURCE_CHANGE
    // EXPBUF answers with the mock's own fd, the same on every call, which it
    // closes at REQBUFS(0) and not at the node's close, as NVIDIA's libv4l2
    // does (#354). Otherwise each EXPBUF is a new fd, as from the kernel.
    bool library_owned_exports{false};
    // Fault injection (#366 review): these EXPBUF calls (1-based, counted per
    // mock) fail with EMFILE, and REQBUFS(0) fails with EIO.
    std::vector<unsigned> fail_expbuf{};
    bool refuse_free{false};
    bool no_source_change{false}; // the open never sees SOURCE_CHANGE (validation_timeout)
};

// The NVIDIA control IDs StatefulDecoder sets (docs/gpu-video.md §8).
inline constexpr std::uint32_t kMockCompleteFrameControl = 0x990b03;
inline constexpr std::uint32_t kMockDisableDpbControl = 0x990b04;

class MockDecoder final : public V4l2Device {
public:
    using Knobs = MockKnobs;

    explicit MockDecoder(Knobs knobs = {}) : knobs_(knobs) {}
    ~MockDecoder() override { release(); }

    // Blocks the next ioctl matching `request` and buffer `type` (0: any)
    // until release(). Entered calls report through wait_blocked().
    void block(unsigned long request, std::uint32_t type = 0) {
        const std::lock_guard lock{gate_mutex_};
        gate_request_ = request;
        gate_type_ = type;
        released_ = false;
    }
    void block_open() { block(0); } // one shot; another handle can still open
    bool wait_blocked(std::chrono::milliseconds budget = std::chrono::seconds{5}) {
        std::unique_lock lock{gate_mutex_};
        return gate_changed_.wait_for(lock, budget, [this] { return blocked_; });
    }
    void release() {
        const std::lock_guard lock{gate_mutex_};
        released_ = true;
        gate_request_.reset();
        gate_changed_.notify_all();
    }

    int open(const char*, int) override {
        gate(0, nullptr);
        const std::lock_guard lock{mutex_};
        ++opens_;
        if (knobs_.fail_open) {
            return fail(EIO);
        }
        const int fd = mock_memfd(1);
        handles_[fd] = std::make_unique<Handle>();
        return fd;
    }
    int close(int fd) override {
        const std::lock_guard lock{mutex_};
        ++closes_;
        if (const auto found = handles_.find(fd); found != handles_.end()) {
            // Buffers never freed: the real library would keep them, and their fds.
            library_fds_leaked_ += static_cast<unsigned>(found->second->library_fds.size());
            for (const auto& [owned, inode] : found->second->library_fds) {
                check_library_fd(owned, inode);
            }
        }
        handles_.erase(fd);
        const int result = ::close(fd);
        return knobs_.fail_close ? fail(EIO) : result;
    }
    int ioctl(int fd, unsigned long request, void* argument) override {
        gate(request, argument);
        const std::lock_guard lock{mutex_};
        ++ioctls_;
        const auto found = handles_.find(fd);
        if (found == handles_.end()) {
            return fail(EBADF);
        }
        return handle(*found->second, request, argument);
    }

    unsigned ioctls() const { return locked(ioctls_); } // those that reached the device
    unsigned opens() const { return locked(opens_); }
    unsigned closes() const { return locked(closes_); }
    unsigned capture_reqbufs() const { return locked(capture_reqbufs_); }
    unsigned restarts() const { return locked(restarts_); }
    unsigned flushes() const { return locked(flushes_); }
    unsigned capture_queued_total() const { return locked(capture_qbufs_); }
    // Every fd handed out by EXPBUF, with the inode it named then.
    std::vector<std::pair<int, ino_t>> exported_fds() const {
        const std::lock_guard lock{mutex_};
        return exported_;
    }
    std::vector<std::uint64_t> output_timestamps() const {
        const std::lock_guard lock{mutex_};
        return output_ids_;
    }
    // The bytes of every non-empty OUTPUT buffer queued, in order.
    std::vector<std::vector<std::uint8_t>> output_payloads() const {
        const std::lock_guard lock{mutex_};
        return output_payloads_;
    }
    // Every S_EXT_CTRLS taken: (id, value).
    std::vector<std::pair<std::uint32_t, std::int32_t>> controls_set() const {
        const std::lock_guard lock{mutex_};
        return controls_set_;
    }
    unsigned controls_refused() const { return locked(controls_refused_); }
    // With library_owned_exports: the mock's own fds that someone else closed
    // (or that name another file) when the node closed.
    unsigned library_fds_lost() const { return locked(library_fds_lost_); }
    // With library_owned_exports: the mock's own fds still open at the node's
    // close because nobody freed the buffers with REQBUFS(0).
    unsigned library_fds_leaked() const { return locked(library_fds_leaked_); }
    unsigned frees() const { return locked(frees_); } // REQBUFS(0) calls

private:
    struct Input {
        std::uint32_t index{};
        std::uint64_t timestamp{};
        bool empty{};
        bool picture{};
        bool eos_raised{};
    };
    struct Done {
        std::uint32_t index{};
        std::uint64_t timestamp{};
        bool picture{true};
        bool last{};
    };

    struct Handle {
        std::map<std::uint32_t, int> allocations;
        std::map<std::uint32_t, std::pair<void*, std::size_t>> outputs;
        std::map<std::uint32_t, int> output_fds;
        std::map<int, ino_t> library_fds; // with library_owned_exports: fd -> inode handed out
        std::deque<Input> pending;
        std::deque<std::uint32_t> outputs_done;
        std::deque<std::uint32_t> capture_free;
        std::deque<Done> capture_done;
        std::deque<std::uint64_t> held;
        std::deque<std::uint32_t> events;
        std::optional<SequenceInfo> sequence;
        std::uint32_t output_bytes{};
        bool output_format_set{};
        bool output_buffers_requested{};
        bool complete_frames{};
        bool output_streaming{};
        bool capture_streaming{};
        bool flush{};
        bool restarted{};
        bool source_change_pending{};
        unsigned pictures{};
        unsigned streamoffs{};

        Handle() = default;
        Handle(const Handle&) = delete;
        Handle& operator=(const Handle&) = delete;
        ~Handle() {
            for (const auto& [index, fd] : allocations) {
                ::close(fd);
            }
            for (const auto& [index, map] : outputs) {
                munmap(map.first, map.second);
            }
            for (const auto& [index, fd] : output_fds) {
                ::close(fd);
            }
        }
        std::uint32_t pitch() const { return (sequence->coded_width + 63) / 64 * 64; }
        std::uint32_t coded_height() const { return (sequence->coded_height + 15) / 16 * 16; }
        std::uint64_t plane1_offset() const { return std::uint64_t{pitch()} * ((coded_height() + 127) / 128 * 128); }
        std::uint64_t allocation_bytes() const {
            const std::uint64_t chroma = std::uint64_t{pitch()} * ((coded_height() / 2 + 63) / 64 * 64);
            return (plane1_offset() + chroma + 4095) / 4096 * 4096;
        }
    };

    template<class T>
    T locked(const T& value) const {
        const std::lock_guard lock{mutex_};
        return value;
    }

    void gate(unsigned long request, void* argument) {
        std::unique_lock lock{gate_mutex_};
        if (gate_request_ != request) {
            return;
        }
        if (gate_type_ != 0 && (request == VIDIOC_QBUF || request == VIDIOC_DQBUF)
            && static_cast<v4l2_buffer*>(argument)->type != gate_type_) {
            return;
        }
        if (request == 0) {
            gate_request_.reset();
        }
        blocked_ = true;
        gate_changed_.notify_all();
        gate_changed_.wait(lock, [this] { return released_; });
        blocked_ = false;
    }

    static int fail(int error) {
        errno = error;
        return -1;
    }

    // Someone else closed the mock's own fd, or its number names another file.
    void check_library_fd(int fd, ino_t inode) {
        struct stat info {};
        if (fstat(fd, &info) != 0 || info.st_ino != inode) {
            ++library_fds_lost_;
        }
    }
    void free_buffers(Handle& h, std::uint32_t type) {
        auto& fds = type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE ? h.output_fds : h.allocations;
        for (const auto& [index, fd] : fds) {
            if (const auto owned = h.library_fds.find(fd); owned != h.library_fds.end()) {
                check_library_fd(fd, owned->second);
                h.library_fds.erase(owned);
            }
            ::close(fd);
        }
        fds.clear();
        if (type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
            for (const auto& [index, map] : h.outputs) {
                munmap(map.first, map.second);
            }
            h.outputs.clear();
        }
    }

    void note_export(int fd) {
        struct stat info {};
        if (fstat(fd, &info) == 0) {
            exported_.emplace_back(fd, info.st_ino);
        }
    }

    void raise_source_change(Handle& h) {
        if (knobs_.no_source_change) {
            return;
        }
        h.events.push_back(V4L2_EVENT_SOURCE_CHANGE);
        if (knobs_.second_source_change) {
            h.events.push_back(V4L2_EVENT_SOURCE_CHANGE);
        }
    }

    void advance(Handle& h) {
        while (h.output_streaming && !h.pending.empty()) {
            const Input input = h.pending.front();
            h.pending.pop_front();
            if (!(knobs_.keep_stream_outputs && h.restarted && !input.empty)) {
                h.outputs_done.push_back(input.index);
            }
            if (input.empty) {
                ++flushes_;
                h.flush = true;
                if (!input.eos_raised) {
                    h.events.push_back(V4L2_EVENT_EOS);
                }
                continue;
            }
            if (input.picture) {
                if (h.restarted) {
                    if (knobs_.source_change_before_picture == static_cast<int>(h.pictures)) {
                        h.events.push_back(V4L2_EVENT_SOURCE_CHANGE);
                    }
                    ++h.pictures;
                    if (knobs_.drop_timestamp == input.timestamp) {
                        continue;
                    }
                }
                h.held.push_back(input.timestamp);
            }
        }
        // One picture is held back until the flush, unless every buffer is
        // known to be a whole access unit.
        const std::size_t hold = h.complete_frames ? 0U : 1U;
        while (h.capture_streaming && !h.capture_free.empty()
               && (h.held.size() > hold || (h.flush && !h.held.empty()))) {
            const std::uint32_t index = h.capture_free.front();
            h.capture_free.pop_front();
            const std::uint64_t timestamp = h.held.front();
            h.held.pop_front();
            h.capture_done.push_back(Done{index, timestamp, true, knobs_.sets_last && h.flush && h.held.empty()});
        }
        if (h.flush && h.held.empty()) {
            h.flush = false;
        }
    }

    int handle(Handle& h, unsigned long request, void* argument) {
        switch (request) {
        case VIDIOC_QUERYCAP:
            return knobs_.fail_querycap ? fail(EIO) : 0;
        case VIDIOC_ENUM_FMT: {
            auto* description = static_cast<v4l2_fmtdesc*>(argument);
            if (description->index > 1) {
                return fail(EINVAL);
            }
            description->pixelformat = description->index == 0 ? V4L2_PIX_FMT_H264 : v4l2_fourcc('H', '2', '6', '5');
            return 0;
        }
        case VIDIOC_S_FMT:
            h.output_bytes = static_cast<v4l2_format*>(argument)->fmt.pix_mp.plane_fmt[0].sizeimage;
            h.output_format_set = true;
            return 0;
        case VIDIOC_S_EXT_CTRLS: {
            const auto* controls = static_cast<v4l2_ext_controls*>(argument);
            if (!knobs_.accepts_input_mode || controls->ctrl_class != V4L2_CTRL_CLASS_CODEC || controls->count != 1
                || !h.output_format_set || h.output_buffers_requested) {
                ++controls_refused_;
                return fail(h.output_buffers_requested ? EBUSY : EINVAL);
            }
            const v4l2_ext_control& control = controls->controls[0];
            if (control.id == kMockDisableDpbControl && knobs_.refuses_dpb) {
                ++controls_refused_;
                return fail(EINVAL);
            }
            if (control.id == kMockCompleteFrameControl && knobs_.refuses_complete_frames) {
                ++controls_refused_;
                return fail(EINVAL);
            }
            if (control.id != kMockCompleteFrameControl && control.id != kMockDisableDpbControl) {
                ++controls_refused_;
                return fail(EINVAL);
            }
            if (control.id == kMockCompleteFrameControl) {
                h.complete_frames = control.value == 0;
            }
            controls_set_.emplace_back(control.id, control.value);
            return 0;
        }
        case VIDIOC_SUBSCRIBE_EVENT:
            return 0;
        case VIDIOC_REQBUFS: {
            auto* buffers = static_cast<v4l2_requestbuffers*>(argument);
            if (buffers->count == 0) {
                ++frees_;
                if (knobs_.refuse_free) {
                    return fail(EIO);
                }
                free_buffers(h, buffers->type);
                return 0;
            }
            if (buffers->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
                h.output_buffers_requested = true;
            }
            if (buffers->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
                ++capture_reqbufs_;
                for (std::uint32_t index = 0; index < buffers->count; ++index) {
                    h.allocations[index] = mock_memfd(h.allocation_bytes());
                }
            }
            return 0;
        }
        case VIDIOC_QUERYBUF: {
            auto* buffer = static_cast<v4l2_buffer*>(argument);
            if (buffer->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
                buffer->m.planes[0].length = h.output_bytes;
            } else {
                buffer->m.planes[0].length = static_cast<std::uint32_t>(h.plane1_offset());
                buffer->m.planes[1].length = static_cast<std::uint32_t>(h.allocation_bytes() - h.plane1_offset());
                buffer->m.planes[1].m.mem_offset = static_cast<std::uint32_t>(h.plane1_offset());
            }
            return 0;
        }
        case VIDIOC_EXPBUF: {
            ++expbufs_;
            if (std::find(knobs_.fail_expbuf.begin(), knobs_.fail_expbuf.end(), expbufs_) != knobs_.fail_expbuf.end()) {
                return fail(EMFILE);
            }
            auto* exported = static_cast<v4l2_exportbuffer*>(argument);
            int own = -1;
            if (exported->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
                if (!h.output_fds.contains(exported->index)) {
                    const int fd = mock_memfd(h.output_bytes);
                    void* map = mmap(nullptr, h.output_bytes, PROT_READ, MAP_SHARED, fd, 0);
                    h.outputs[exported->index] = {map, h.output_bytes};
                    h.output_fds[exported->index] = fd;
                }
                own = h.output_fds.at(exported->index);
            } else {
                own = h.allocations.at(exported->index);
            }
            if (knobs_.library_owned_exports) {
                struct stat info {};
                fstat(own, &info);
                h.library_fds.emplace(own, info.st_ino);
                exported->fd = own;
            } else {
                exported->fd = dup(own);
            }
            note_export(exported->fd);
            return 0;
        }
        case VIDIOC_G_FMT: {
            auto& format = static_cast<v4l2_format*>(argument)->fmt.pix_mp;
            format.width = h.sequence->coded_width;
            format.height = h.coded_height();
            format.pixelformat = V4L2_PIX_FMT_NV12M;
            format.num_planes = 2;
            format.plane_fmt[0].bytesperline = h.sequence->coded_width;
            format.plane_fmt[1].bytesperline = h.sequence->coded_width;
            return 0;
        }
        case VIDIOC_G_CROP:
            static_cast<v4l2_crop*>(argument)->c =
                v4l2_rect{0, 0, h.sequence->visible.width, h.sequence->visible.height};
            return 0;
        case VIDIOC_G_CTRL:
            static_cast<v4l2_control*>(argument)->value = static_cast<std::int32_t>(knobs_.min_buffers);
            return 0;
        case VIDIOC_STREAMON: {
            const int type = *static_cast<int*>(argument);
            if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
                h.capture_streaming = true;
                return 0;
            }
            h.output_streaming = true;
            if (h.streamoffs >= 2) {
                h.streamoffs = 0;
                ++restarts_;
                h.restarted = true;
                if (knobs_.source_change_after_restart) {
                    h.events.push_back(V4L2_EVENT_SOURCE_CHANGE);
                }
            }
            return 0;
        }
        case VIDIOC_STREAMOFF: {
            const int type = *static_cast<int*>(argument);
            ++h.streamoffs;
            if (type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
                h.output_streaming = false;
                h.pending.clear();
                h.outputs_done.clear();
                h.held.clear();
                h.events.clear();
                h.flush = false;
            } else {
                h.capture_streaming = false;
                h.capture_free.clear();
                h.capture_done.clear();
                if (knobs_.replace_allocation_after_restart && !h.allocations.empty() && h.streamoffs >= 2) {
                    h.library_fds.erase(h.allocations[1]);
                    ::close(h.allocations[1]);
                    h.allocations[1] = mock_memfd(h.allocation_bytes());
                }
            }
            return 0;
        }
        case VIDIOC_QBUF: {
            const auto* buffer = static_cast<v4l2_buffer*>(argument);
            if (buffer->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
                ++capture_qbufs_;
                h.capture_free.push_back(buffer->index);
                return 0;
            }
            Input input;
            input.index = buffer->index;
            input.timestamp = static_cast<std::uint64_t>(buffer->timestamp.tv_sec) * 1000000U
                + static_cast<std::uint64_t>(buffer->timestamp.tv_usec);
            const std::uint32_t used = buffer->m.planes[0].bytesused;
            input.empty = used == 0;
            if (input.empty && h.restarted && flush_refusals_ < knobs_.stream_flush_again) {
                ++flush_refusals_;
                return fail(EAGAIN);
            }
            output_ids_.push_back(input.timestamp);
            if (!input.empty) {
                const auto* data = static_cast<const std::uint8_t*>(h.outputs.at(buffer->index).first);
                output_payloads_.emplace_back(data, data + used);
                const auto info = inspect_access_unit(knobs_.codec, {data, used});
                input.picture = info.has_picture;
                if (info.sequence && !h.sequence) {
                    h.sequence = info.sequence;
                    h.source_change_pending = true; // a lone AU raises nothing (measured)
                } else if (h.source_change_pending) {
                    h.source_change_pending = false;
                    raise_source_change(h);
                }
            }
            if (input.empty && h.source_change_pending) {
                h.source_change_pending = false;
                if (knobs_.eos_before_source_change) {
                    h.events.push_back(V4L2_EVENT_EOS);
                    input.eos_raised = true;
                }
                raise_source_change(h);
            }
            h.pending.push_back(input);
            return 0;
        }
        case VIDIOC_DQBUF: {
            advance(h);
            auto* buffer = static_cast<v4l2_buffer*>(argument);
            if (buffer->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
                if (h.outputs_done.empty()) {
                    return fail(EAGAIN);
                }
                buffer->index = h.outputs_done.front();
                h.outputs_done.pop_front();
                buffer->flags = knobs_.output_error_on_stream && h.restarted ? V4L2_BUF_FLAG_ERROR : 0;
                return 0;
            }
            if (h.capture_done.empty()) {
                return fail(EAGAIN);
            }
            const Done done = h.capture_done.front();
            h.capture_done.pop_front();
            buffer->index = done.index;
            buffer->flags = done.last ? V4L2_BUF_FLAG_LAST : 0;
            buffer->timestamp.tv_sec = static_cast<time_t>(done.timestamp / 1000000U);
            buffer->timestamp.tv_usec = static_cast<suseconds_t>(done.timestamp % 1000000U);
            buffer->m.planes[0].bytesused = done.picture ? static_cast<std::uint32_t>(h.plane1_offset()) : 0;
            buffer->m.planes[1].bytesused = done.picture ? static_cast<std::uint32_t>(h.plane1_offset() / 2) : 0;
            return 0;
        }
        case VIDIOC_DQEVENT: {
            advance(h);
            if (h.events.empty()) {
                return fail(ENOENT);
            }
            static_cast<v4l2_event*>(argument)->type = h.events.front();
            h.events.pop_front();
            return 0;
        }
        default:
            return fail(EINVAL);
        }
    }

    const Knobs knobs_;
    mutable std::mutex mutex_;
    std::map<int, std::unique_ptr<Handle>> handles_;
    std::vector<std::uint64_t> output_ids_;
    std::vector<std::vector<std::uint8_t>> output_payloads_;
    std::vector<std::pair<std::uint32_t, std::int32_t>> controls_set_;
    unsigned controls_refused_{};
    unsigned library_fds_lost_{};
    unsigned library_fds_leaked_{};
    unsigned expbufs_{};
    unsigned frees_{};
    unsigned opens_{};
    unsigned closes_{};
    unsigned capture_reqbufs_{};
    unsigned restarts_{};
    unsigned flushes_{};
    unsigned capture_qbufs_{};
    unsigned ioctls_{};
    std::vector<std::pair<int, ino_t>> exported_;
    unsigned flush_refusals_{};

    std::mutex gate_mutex_;
    std::condition_variable gate_changed_;
    std::optional<unsigned long> gate_request_;
    std::uint32_t gate_type_{};
    bool blocked_{};
    bool released_{true};
};

} // namespace aa::consumer::gpu::test
