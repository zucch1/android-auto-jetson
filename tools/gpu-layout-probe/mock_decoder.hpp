// SPDX-License-Identifier: GPL-3.0-or-later
// A mock stateful V4L2 decoder and a fake sampler for selftest.cpp, so whole
// probe runs (drain, restart, verdicts, exit status) are checked on any host.
// By default it behaves as the L4T R39.2.2 decoder was measured to: the last
// picture is held until an empty OUTPUT buffer, V4L2_DEC_CMD_STOP is accepted
// without effect, and CAPTURE never returns V4L2_BUF_FLAG_LAST. Knobs bend it.
#pragma once

#include "probe_run.hpp"

#include <cstdlib>
#include <deque>
#include <filesystem>

namespace aa::gpu_probe::mock {

constexpr unsigned kSide = 16;
constexpr unsigned kLuma = kSide * kSide;
constexpr unsigned kFrameBytes = kLuma * 3 / 2;
constexpr std::size_t kOutputBytes = 65536;
constexpr std::uint64_t kModifier = 0xa;

struct Knobs {
    unsigned min_buffers{3};       // granted CAPTURE buffers: this + 2
    bool stop_flushes{false};      // STOP (with CAPTURE streaming) flushes
    bool sets_last{false};         // a drain ends with V4L2_BUF_FLAG_LAST
    bool stop_loses_picture{false}; // STOP drains to LAST but drops the last picture
    int output_error_on_open{0};    // handle number (1 first) whose first OUTPUT return is flagged ERROR
    bool output_error_after_restart{false};
    unsigned unsolicited_last_at{0}; // this AU's picture (1 first) is emitted with LAST, no drain asked
    bool drain_raises_source_change{false}; // a drain also raises SOURCE_CHANGE (a boundary LAST)
    int output_qbuf_error_at{-1};    // the OUTPUT QBUF of this AU (0 first) fails
    int output_qbuf_errno{EIO};
    bool output_qbuf_error_persists{false}; // else it fails once
    int duplicate_timestamp_at{-1}; // this picture repeats the previous one's timestamp
    int unknown_timestamp_at{-1};   // this picture carries a timestamp nobody queued
    bool capture_error_at_end{false}; // CAPTURE DQBUF: EIO instead of EAGAIN once all is out
    int fail_requeue_after{-1};     // the CAPTURE requeue following this many dequeues fails
    // after a restart (STREAMOFF both, STREAMON):
    bool restart_source_change{false};
    int restart_replaces_plane{-1}; // this plane of buffer 1 gets another allocation
    int restart_drops_picture{-1};
    // sampler:
    int pitch_matters_on_index{-1}; // the second pitch differs on this CAPTURE index
    bool second_clip_garbage{false};
};

struct Input {
    std::uint32_t index{};
    std::uint64_t timestamp{};
    unsigned ordinal{};
    bool end_of_stream{};
};

struct Done {
    std::uint32_t index{};
    std::uint64_t timestamp{};
    bool picture{true}, last{};
};

struct Handle {
    bool output_streaming{}, capture_streaming{}, source_change_raised{}, draining{}, eos_due{}, last_emitted{},
        last_dequeued{}, lossy_drain{}, output_error_sent{}, drain_change_sent{}, qbuf_error_sent{};
    unsigned streamoffs{}, restarts{}, data_inputs{}, emitted{}, dequeued{};
    std::deque<Input> pending;
    std::deque<std::uint32_t> outputs_done, capture_free;
    std::deque<Input> decoded;
    std::deque<Done> capture_done;
    std::deque<std::uint32_t> events;
    std::map<std::uint32_t, int> allocations;       // index -> memfd
    std::map<std::uint32_t, int> replaced;          // plane of buffer 1 -> memfd
    std::map<std::uint32_t, unsigned> content;      // index -> picture ordinal
    std::uint64_t previous_timestamp{};
};

struct State {
    Knobs knobs;
    Handle handle;
    unsigned opens{}, stops{}, stops_before_capture_streaming{}, capture_dequeues_after_last{};
};

inline State& state() {
    static State instance;
    return instance;
}

inline int memfd(std::size_t size) {
    const int fd = memfd_create("mock", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, static_cast<off_t>(size)) != 0) {
        std::abort();
    }
    return fd;
}

inline void advance() {
    Handle& handle = state().handle;
    const Knobs& knobs = state().knobs;
    while (handle.output_streaming && !handle.pending.empty()) {
        const Input input = handle.pending.front();
        handle.pending.pop_front();
        handle.outputs_done.push_back(input.index);
        if (input.end_of_stream) {
            handle.draining = true;
            handle.eos_due = true;
            continue;
        }
        handle.decoded.push_back(input);
        if (!handle.source_change_raised) {
            handle.source_change_raised = true;
            handle.events.push_back(V4L2_EVENT_SOURCE_CHANGE);
        }
    }
    if (handle.draining && knobs.drain_raises_source_change && !handle.drain_change_sent) {
        handle.drain_change_sent = true;
        handle.events.push_back(V4L2_EVENT_SOURCE_CHANGE);
    }
    const bool eager = knobs.unsolicited_last_at > 0 && handle.data_inputs >= knobs.unsolicited_last_at;
    const std::size_t held = handle.draining || eager ? 0 : 1;
    while (handle.output_streaming && handle.capture_streaming && !handle.last_emitted && handle.decoded.size() > held
           && !handle.capture_free.empty()) {
        const Input input = handle.decoded.front();
        handle.decoded.pop_front();
        if (handle.lossy_drain && handle.decoded.empty()) {
            continue;
        }
        if (handle.restarts > 0 && static_cast<int>(input.ordinal) == knobs.restart_drops_picture) {
            continue;
        }
        const std::uint32_t index = handle.capture_free.front();
        handle.capture_free.pop_front();
        std::uint64_t timestamp = input.timestamp;
        if (static_cast<int>(handle.emitted) == knobs.duplicate_timestamp_at) {
            timestamp = handle.previous_timestamp;
        }
        if (static_cast<int>(handle.emitted) == knobs.unknown_timestamp_at) {
            timestamp = 999999999;
        }
        handle.previous_timestamp = timestamp;
        ++handle.emitted;
        handle.content[index] = input.ordinal;
        const bool last = (knobs.sets_last && handle.draining && handle.decoded.empty())
            || input.ordinal + 1 == knobs.unsolicited_last_at;
        handle.last_emitted = last;
        handle.capture_done.push_back(Done{index, timestamp, true, last});
    }
    if (handle.draining && handle.decoded.empty() && handle.capture_streaming) {
        if ((knobs.sets_last || handle.lossy_drain) && !handle.last_emitted && !handle.capture_free.empty()) {
            handle.capture_done.push_back(Done{handle.capture_free.front(), 0, false, true});
            handle.capture_free.pop_front();
            handle.last_emitted = true;
        }
        if (handle.eos_due) {
            handle.eos_due = false;
            handle.events.push_back(V4L2_EVENT_EOS);
        }
    }
}

inline int fail(int error) {
    errno = error;
    return -1;
}

inline int ioctl_call(int, unsigned long request, ...) {
    va_list args;
    va_start(args, request);
    void* argument = va_arg(args, void*);
    va_end(args);
    State& mock = state();
    Handle& handle = mock.handle;
    const Knobs& knobs = mock.knobs;
    switch (request) {
    case VIDIOC_ENUM_FMT: {
        auto* description = static_cast<v4l2_fmtdesc*>(argument);
        if (description->index != 0) {
            return fail(EINVAL);
        }
        description->pixelformat = fourcc_of('H', '2', '6', '4');
        return 0;
    }
    case VIDIOC_S_FMT:
    case VIDIOC_SUBSCRIBE_EVENT:
        return 0;
    case VIDIOC_REQBUFS: {
        auto* buffers = static_cast<v4l2_requestbuffers*>(argument);
        if (buffers->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            for (std::uint32_t index = 0; index < buffers->count; ++index) {
                handle.allocations[index] = memfd(kFrameBytes);
            }
        }
        return 0;
    }
    case VIDIOC_QUERYBUF: {
        auto* buffer = static_cast<v4l2_buffer*>(argument);
        if (buffer->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
            buffer->m.planes[0].length = kOutputBytes;
        } else {
            buffer->m.planes[0].length = kLuma;
            buffer->m.planes[1].length = kLuma / 2;
            buffer->m.planes[1].m.mem_offset = kLuma;
        }
        return 0;
    }
    case VIDIOC_EXPBUF: {
        auto* exported = static_cast<v4l2_exportbuffer*>(argument);
        if (exported->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
            exported->fd = memfd(kOutputBytes);
            return 0;
        }
        const auto replaced = handle.replaced.find(exported->plane);
        const int source = exported->index == 1 && replaced != handle.replaced.end()
            ? replaced->second
            : handle.allocations.at(exported->index);
        exported->fd = dup(source);
        return 0;
    }
    case VIDIOC_G_FMT: {
        auto& format = static_cast<v4l2_format*>(argument)->fmt.pix_mp;
        format.width = kSide;
        format.height = kSide;
        format.pixelformat = fourcc_of('N', 'M', '1', '2');
        format.num_planes = 2;
        format.plane_fmt[0].bytesperline = kSide;
        format.plane_fmt[1].bytesperline = kSide;
        return 0;
    }
    case VIDIOC_G_CROP: {
        static_cast<v4l2_crop*>(argument)->c = v4l2_rect{0, 0, kSide, kSide};
        return 0;
    }
    case VIDIOC_G_CTRL:
        static_cast<v4l2_control*>(argument)->value = static_cast<std::int32_t>(knobs.min_buffers);
        return 0;
    case VIDIOC_STREAMON: {
        const int type = *static_cast<int*>(argument);
        if (type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
            handle.output_streaming = true;
            if (handle.streamoffs >= 2) {
                handle.streamoffs = 0;
                ++handle.restarts;
                handle.output_error_sent = false;
                if (knobs.restart_source_change) {
                    handle.events.push_back(V4L2_EVENT_SOURCE_CHANGE);
                }
                if (knobs.restart_replaces_plane >= 0) {
                    handle.replaced[static_cast<std::uint32_t>(knobs.restart_replaces_plane)] = memfd(kFrameBytes);
                }
            }
        } else {
            handle.capture_streaming = true;
        }
        return 0;
    }
    case VIDIOC_STREAMOFF: {
        const int type = *static_cast<int*>(argument);
        ++handle.streamoffs;
        if (type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
            handle.output_streaming = false;
            handle.pending.clear();
            handle.outputs_done.clear();
            handle.decoded.clear();
            handle.events.clear();
            handle.draining = handle.eos_due = handle.lossy_drain = false;
            handle.data_inputs = handle.emitted = 0;
        } else {
            handle.capture_streaming = false;
            handle.capture_free.clear();
            handle.capture_done.clear();
            handle.last_emitted = handle.last_dequeued = false;
            handle.dequeued = 0;
        }
        return 0;
    }
    case VIDIOC_QBUF: {
        const auto* buffer = static_cast<v4l2_buffer*>(argument);
        if (buffer->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            if (static_cast<int>(handle.dequeued) == knobs.fail_requeue_after) {
                ++handle.dequeued; // fail once
                return fail(EIO);
            }
            handle.capture_free.push_back(buffer->index);
            return 0;
        }
        const std::uint64_t timestamp = static_cast<std::uint64_t>(buffer->timestamp.tv_sec) * 1000000U
            + static_cast<std::uint64_t>(buffer->timestamp.tv_usec);
        const bool end = buffer->m.planes[0].bytesused == 0;
        if (!end && static_cast<int>(handle.data_inputs) == knobs.output_qbuf_error_at
            && (knobs.output_qbuf_error_persists || !handle.qbuf_error_sent)) {
            handle.qbuf_error_sent = true;
            return fail(knobs.output_qbuf_errno);
        }
        handle.pending.push_back(Input{buffer->index, timestamp, end ? 0 : handle.data_inputs++, end});
        return 0;
    }
    case VIDIOC_DQBUF: {
        advance();
        auto* buffer = static_cast<v4l2_buffer*>(argument);
        if (buffer->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
            if (handle.outputs_done.empty()) {
                return fail(EAGAIN);
            }
            buffer->index = handle.outputs_done.front();
            handle.outputs_done.pop_front();
            const bool flag = handle.restarts > 0
                ? knobs.output_error_after_restart
                : static_cast<int>(mock.opens) == knobs.output_error_on_open;
            buffer->flags = flag && !handle.output_error_sent ? V4L2_BUF_FLAG_ERROR : 0;
            handle.output_error_sent = handle.output_error_sent || flag;
            return 0;
        }
        if (handle.last_dequeued) {
            ++mock.capture_dequeues_after_last;
            return fail(EPIPE);
        }
        if (handle.capture_done.empty()) {
            return fail(knobs.capture_error_at_end && handle.draining && handle.decoded.empty() ? EIO : EAGAIN);
        }
        const Done done = handle.capture_done.front();
        handle.capture_done.pop_front();
        ++handle.dequeued;
        buffer->index = done.index;
        buffer->length = 2;
        buffer->m.planes[0].bytesused = done.picture ? kLuma : 0;
        buffer->m.planes[1].bytesused = done.picture ? kLuma / 2 : 0;
        buffer->timestamp.tv_sec = static_cast<time_t>(done.timestamp / 1000000U);
        buffer->timestamp.tv_usec = static_cast<suseconds_t>(done.timestamp % 1000000U);
        buffer->flags = done.last ? V4L2_BUF_FLAG_LAST : 0;
        handle.last_dequeued = done.last;
        return 0;
    }
    case VIDIOC_DQEVENT: {
        advance();
        if (handle.events.empty()) {
            return fail(ENOENT);
        }
        static_cast<v4l2_event*>(argument)->type = handle.events.front();
        handle.events.pop_front();
        return 0;
    }
    case VIDIOC_DECODER_CMD:
        ++mock.stops;
        if (!handle.capture_streaming) {
            ++mock.stops_before_capture_streaming; // succeeds without draining
        } else if (knobs.stop_flushes || knobs.stop_loses_picture) {
            handle.draining = true;
            handle.lossy_drain = knobs.stop_loses_picture;
        }
        return 0;
    default:
        return fail(ENOTTY);
    }
}

inline int open_call(const char*, int, ...) {
    State& mock = state();
    ++mock.opens;
    mock.handle = Handle{};
    return memfd(1);
}

inline int close_call(int fd) {
    for (const auto& [index, allocation] : state().handle.allocations) {
        close(allocation);
    }
    for (const auto& [plane, allocation] : state().handle.replaced) {
        close(allocation);
    }
    return close(fd);
}

inline V4l2 api() { return V4l2{open_call, close_call, ioctl_call}; }

// Reference frame `ordinal` of a clip: flat luma that differs per picture.
inline std::vector<std::uint8_t> frame(unsigned ordinal) {
    std::vector<std::uint8_t> i420(kFrameBytes, 128);
    std::fill(i420.begin(), i420.begin() + kLuma, static_cast<std::uint8_t>(30 + ordinal * 7));
    return i420;
}

struct FakeSampler final : Sampler {
    std::vector<std::pair<std::uint64_t, bool>> modifiers(std::uint32_t) override { return {{kModifier, true}}; }
    std::string describe(std::uint32_t) override { return "\"vendor\":\"mock\",\"version\":\"0\",\"modifiers\":[]"; }
    bool sample(const SampleRequest& request, std::vector<std::uint8_t>& rgba, int& error) override {
        if (!request.has_modifier) {
            error = kEglBadAccess;
            return false;
        }
        const Handle& handle = state().handle;
        const bool garbage = state().knobs.second_clip_garbage && handle.restarts > 0;
        const auto picture = frame(garbage ? 20 : handle.content.at(request.buffer_index));
        rgba = i420_to_rgba(picture.data(), kSide, kSide, Matrix::bt709);
        if (static_cast<int>(request.buffer_index) == state().knobs.pitch_matters_on_index && request.pitch != kSide) {
            rgba[0] = static_cast<std::uint8_t>(rgba[0] ^ 1U);
        }
        return true;
    }
};

// An H.264 Annex-B clip of `pictures` access units (SPS, PPS, IDR, then P).
inline std::vector<std::uint8_t> clip(unsigned pictures) {
    std::vector<std::uint8_t> data{0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1f, 0, 0, 0, 1, 0x68, 0xce, 0x38, 0x80,
                                   0, 0, 0, 1, 0x65, 0x88, 0x84, 0x01};
    for (unsigned i = 1; i < pictures; ++i) {
        data.insert(data.end(), {0, 0, 0, 1, 0x41, 0x9a, 0x02});
    }
    return data;
}

// A temporary reference file of `frames` I420 pictures, removed on destruction.
struct ReferenceFile {
    std::string path;
    explicit ReferenceFile(unsigned frames) {
        std::string pattern = (std::filesystem::temp_directory_path() / "gpu-probe-ref-XXXXXX").string();
        const int fd = mkstemp(pattern.data());
        if (fd < 0) {
            std::abort();
        }
        for (unsigned i = 0; i < frames; ++i) {
            const auto picture = frame(i);
            if (write(fd, picture.data(), picture.size()) != static_cast<ssize_t>(picture.size())) {
                std::abort();
            }
        }
        close(fd);
        path = pattern;
    }
    ReferenceFile(const ReferenceFile&) = delete;
    ReferenceFile& operator=(const ReferenceFile&) = delete;
    ~ReferenceFile() { unlink(path.c_str()); }
};

// A whole run: two clips of `pictures`, references, two pitches.
struct Scenario {
    unsigned pictures;
    ReferenceFile reference, second_reference;
    RunConfig config;
    explicit Scenario(unsigned count = 8, unsigned reference_frames = 0)
        : pictures(count), reference(reference_frames == 0 ? count : reference_frames), second_reference(count) {
        config.clip = clip(count);
        config.second_clip = clip(count);
        config.clip_path = "a.h264";
        config.second_clip_path = "b.h264";
        config.reference = reference.path;
        config.second_reference = second_reference.path;
        config.expected_pictures = count;
        config.second_expected_pictures = count;
        config.sweep_frames = 3;
        config.check_frames = count < 6 ? count : 6;
        config.pitches = {kSide, 64};
        config.idle_ms = 40;
        config.qualifying_idle_ms = 40;
        config.limit_s = 5;
    }
    RunReport run(const Knobs& knobs = {}) {
        state() = State{};
        state().knobs = knobs;
        FakeSampler sampler;
        return run_experiment(api(), sampler, config);
    }
};

} // namespace aa::gpu_probe::mock
