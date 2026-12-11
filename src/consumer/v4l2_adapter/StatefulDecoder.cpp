// SPDX-License-Identifier: GPL-3.0-or-later
#include "StatefulDecoder.hpp"

#include <linux/videodev2.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace aa::consumer::gpu::v4l2 {

namespace {

constexpr std::uint32_t kMaxCaptureBuffers = 32;

// Two NVIDIA decoder controls, by number only (owner decision, #85): the IDs
// are those of NVIDIA's public Jetson V4L2 video decoder API documentation and
// of the system's v4l2_nv_extensions.h, V4L2_CID_MPEG_BASE + 515 and + 516.
// No NVIDIA header is included or copied. Both are set with S_EXT_CTRLS in the
// codec class after S_FMT(OUTPUT) and before REQBUFS(OUTPUT): measured on the
// L4T R39.2.2 decoder, which refuses them through S_CTRL. (NVIDIA's reference
// sets both plane formats first; here the CAPTURE format is only read after
// SOURCE_CHANGE.)
// V4L2_CID_MPEG_VIDEO_DISABLE_COMPLETE_FRAME_INPUT, set to 0: whole frames.
constexpr std::uint32_t kNvDisableCompleteFrameInput = 0x990b03;
// V4L2_CID_MPEG_VIDEO_DISABLE_DPB, set to 1.
constexpr std::uint32_t kNvDisableDpb = 0x990b04;

std::string fourcc_text(std::uint32_t code) {
    std::string text;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        const auto c = static_cast<char>((code >> shift) & 0xffU);
        text += (c >= 32 && c < 127) ? c : '?';
    }
    return text;
}

struct Identity {
    std::uint64_t inode{};
    std::uint64_t size{};
};

std::optional<Identity> identity_of(int fd) {
    struct stat info {};
    if (fstat(fd, &info) != 0) {
        return std::nullopt;
    }
    const off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0) {
        return std::nullopt;
    }
    lseek(fd, 0, SEEK_SET);
    return Identity{static_cast<std::uint64_t>(info.st_ino), static_cast<std::uint64_t>(end)};
}

Refusal missing(std::string cause) { return Refusal{GpuRefusal::runtime_missing, std::move(cause)}; }

} // namespace

const char* control_result_name(ControlResult result) noexcept {
    switch (result) {
    case ControlResult::applied: return "applied";
    case ControlResult::refused: return "refused";
    case ControlResult::not_requested: break;
    }
    return "not_requested";
}

int StatefulDecoder::xioctl(unsigned long request, void* argument) {
    for (;;) {
        const int result = device_->ioctl(fd_, request, argument);
        if (result == -1 && errno == EINTR) {
            continue;
        }
        return result;
    }
}

bool StatefulDecoder::call(unsigned long request, void* argument, const char* name) {
    if (xioctl(request, argument) == 0) {
        return true;
    }
    last_error_ = std::string{name} + ":errno=" + std::to_string(errno);
    return false;
}

// 0, or the errno of the refusal (-1 when the call left none).
int StatefulDecoder::set_codec_control(std::uint32_t id, std::int32_t value) {
    v4l2_ext_control control{};
    control.id = id;
    control.value = value;
    v4l2_ext_controls controls{};
    controls.ctrl_class = V4L2_CTRL_CLASS_CODEC;
    controls.count = 1;
    controls.controls = &control;
    errno = 0;
    if (xioctl(VIDIOC_S_EXT_CTRLS, &controls) == 0) {
        return 0;
    }
    return errno != 0 ? errno : -1;
}

int StatefulDecoder::own_export(int exported) const noexcept {
    return library_owns_exports_ ? ::fcntl(exported, F_DUPFD_CLOEXEC, 0) : exported;
}

Io StatefulDecoder::failed(const char* name) {
    last_error_ = std::string{name} + ":errno=" + std::to_string(errno);
    return Io::failed;
}

std::variant<std::unique_ptr<StatefulDecoder>, Refusal> StatefulDecoder::open(
    std::shared_ptr<V4l2Device> device, const std::string& path, protocol::VideoCodec codec,
    std::uint32_t output_buffers, std::size_t output_bytes, InputMode mode) {
    if (!device || output_buffers == 0 || output_bytes == 0 || output_bytes > UINT32_MAX) {
        return missing("decoder_config");
    }
    if (codec != protocol::VideoCodec::h264 && codec != protocol::VideoCodec::h265) {
        return Refusal{GpuRefusal::codec_unsupported, "codec"};
    }
    std::unique_ptr<StatefulDecoder> decoder{new StatefulDecoder{std::move(device)}};
    // Every refusal below tears the half-open decoder down here: a teardown
    // that cannot finish (a refused free, an export of unknown owner, a stall)
    // keeps its node and buffers, and says so as restart_required, so the
    // caller latches a process restart instead of leaking one per open.
    const auto refused = [&]() -> std::optional<Refusal> {
        decoder->fd_ = decoder->device_->open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (decoder->fd_ < 0) {
            return missing("decoder_open:errno=" + std::to_string(errno));
        }
        // The coded format the decoder offers (E3 recorded 'H265' where the UAPI
        // names 'HEVC'); S_FMT must keep it.
        std::vector<std::uint32_t> offered;
        for (std::uint32_t index = 0; index < 64; ++index) {
            v4l2_fmtdesc description{};
            description.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            description.index = index;
            if (decoder->xioctl(VIDIOC_ENUM_FMT, &description) != 0) {
                break;
            }
            offered.push_back(description.pixelformat);
        }
        const std::vector<std::uint32_t> preferred = codec == protocol::VideoCodec::h264
            ? std::vector<std::uint32_t>{V4L2_PIX_FMT_H264}
            : std::vector<std::uint32_t>{V4L2_PIX_FMT_HEVC, v4l2_fourcc('H', '2', '6', '5')};
        const auto chosen = std::find_first_of(preferred.begin(), preferred.end(), offered.begin(), offered.end());
        if (chosen == preferred.end()) {
            return Refusal{GpuRefusal::codec_unsupported, "decoder_offers_no_format"};
        }
        v4l2_format format{};
        format.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        format.fmt.pix_mp.pixelformat = *chosen;
        format.fmt.pix_mp.num_planes = 1;
        format.fmt.pix_mp.plane_fmt[0].sizeimage = static_cast<std::uint32_t>(output_bytes);
        if (!decoder->call(VIDIOC_S_FMT, &format, "S_FMT(OUTPUT)")) {
            return missing(decoder->last_error_);
        }
        if (format.fmt.pix_mp.pixelformat != *chosen) {
            return Refusal{GpuRefusal::codec_unsupported, "format_replaced:" + fourcc_text(format.fmt.pix_mp.pixelformat)};
        }
        // The input mode, between the OUTPUT format and its buffers (measured, see
        // above). It lasts for the handle, restarts included.
        InputModeResult& result = decoder->input_mode_;
        if (mode.complete_frames) {
            result.complete_frames_errno = decoder->set_codec_control(kNvDisableCompleteFrameInput, 0);
            result.complete_frames =
                result.complete_frames_errno == 0 ? ControlResult::applied : ControlResult::refused;
        }
        if (mode.disable_dpb) {
            result.disable_dpb_errno = decoder->set_codec_control(kNvDisableDpb, 1);
            result.disable_dpb = result.disable_dpb_errno == 0 ? ControlResult::applied : ControlResult::refused;
        }
        v4l2_requestbuffers request{};
        request.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        request.memory = V4L2_MEMORY_MMAP;
        request.count = output_buffers;
        const bool requested = decoder->call(VIDIOC_REQBUFS, &request, "REQBUFS(OUTPUT)");
        decoder->output_allocated_ = requested && request.count != 0;
        if (!requested || request.count == 0 || request.count > kMaxCaptureBuffers) {
            return missing("output_buffers:" + decoder->last_error_);
        }
        decoder->output_capacity_ = output_bytes;
        for (std::uint32_t index = 0; index < request.count; ++index) {
            v4l2_plane planes[VIDEO_MAX_PLANES]{};
            v4l2_buffer buffer{};
            buffer.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            buffer.memory = V4L2_MEMORY_MMAP;
            buffer.index = index;
            buffer.length = 1;
            buffer.m.planes = planes;
            if (!decoder->call(VIDIOC_QUERYBUF, &buffer, "QUERYBUF(OUTPUT)")) {
                return missing(decoder->last_error_);
            }
            // §13: the negotiated access-unit limit must fit the real allocation.
            if (planes[0].length < output_bytes) {
                return Refusal{GpuRefusal::codec_unsupported,
                               "output_buffer_too_small:" + std::to_string(planes[0].length)};
            }
            // v4l2_mmap of OUTPUT buffers fails with ENODEV on this decoder;
            // EXPBUF + mmap works (E3).
            v4l2_exportbuffer exported{};
            exported.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            exported.index = index;
            exported.flags = O_RDWR | O_CLOEXEC;
            if (!decoder->call(VIDIOC_EXPBUF, &exported, "EXPBUF(OUTPUT)")) {
                return missing(decoder->last_error_);
            }
            if (index == 0) {
                // Who owns an export (#354): the kernel hands out a new fd on each
                // call, NVIDIA's libv4l2 its own fd, the same number every time.
                // Until the second call answers, the first export is held as of
                // unknown ownership; close() settles it.
                decoder->unprobed_export_ = exported.fd;
                if (!decoder->probe_export_ownership()) {
                    return missing(decoder->last_error_);
                }
                decoder->unprobed_export_ = -1; // recorded below, as its owner says
            }
            Output output;
            output.fd = decoder->own_export(exported.fd);
            if (output.fd < 0) {
                return missing("dup(OUTPUT):errno=" + std::to_string(errno));
            }
            output.length = planes[0].length;
            output.map = mmap(nullptr, output.length, PROT_READ | PROT_WRITE, MAP_SHARED, output.fd, 0);
            if (output.map == MAP_FAILED) {
                ::close(output.fd);
                return missing("mmap(OUTPUT):errno=" + std::to_string(errno));
            }
            decoder->outputs_.push_back(output);
        }
        v4l2_event_subscription source_change{};
        source_change.type = V4L2_EVENT_SOURCE_CHANGE;
        if (!decoder->call(VIDIOC_SUBSCRIBE_EVENT, &source_change, "SUBSCRIBE_EVENT(SOURCE_CHANGE)")) {
            return missing(decoder->last_error_);
        }
        v4l2_event_subscription end_of_stream{};
        end_of_stream.type = V4L2_EVENT_EOS;
        static_cast<void>(decoder->xioctl(VIDIOC_SUBSCRIBE_EVENT, &end_of_stream)); // recorded only
        int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        if (!decoder->call(VIDIOC_STREAMON, &type, "STREAMON(OUTPUT)")) {
            return missing(decoder->last_error_);
        }
        return std::nullopt;
    }();
    if (!refused) {
        return decoder;
    }
    if (!decoder->close()) {
        return Refusal{GpuRefusal::restart_required, "decoder_teardown_unresolved:" + describe(*refused)};
    }
    return *refused;
}

StatefulDecoder::~StatefulDecoder() { close(); }

void StatefulDecoder::stream_off() noexcept {
    int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    static_cast<void>(xioctl(VIDIOC_STREAMOFF, &type));
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    static_cast<void>(xioctl(VIDIOC_STREAMOFF, &type));
    capture_streaming_ = false;
}

bool StatefulDecoder::probe_export_ownership() noexcept {
    v4l2_exportbuffer again{};
    again.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    again.index = 0;
    again.flags = O_RDWR | O_CLOEXEC;
    if (!call(VIDIOC_EXPBUF, &again, "EXPBUF(OUTPUT)")) {
        return false;
    }
    library_owns_exports_ = again.fd == unprobed_export_;
    if (!library_owns_exports_) {
        ::close(again.fd);
    }
    return true;
}

bool StatefulDecoder::free_buffers() noexcept {
    // REQBUFS(0) is where NVIDIA's libv4l2 destroys its buffers and closes the
    // fds it answered EXPBUF with; it does not at v4l2_close (#354, measured).
    // What this decoder holds are its own fds, so a GPU still sampling one
    // keeps the memory. A refused free on an allocated queue leaves the
    // library's buffers and fds in place: not reclaimed.
    bool freed = true;
    for (auto [type, allocated] : {std::pair{V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, &capture_allocated_},
                                   std::pair{V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, &output_allocated_}}) {
        if (!*allocated) {
            continue;
        }
        v4l2_requestbuffers request{};
        request.type = type;
        request.memory = V4L2_MEMORY_MMAP;
        request.count = 0;
        if (call(VIDIOC_REQBUFS, &request, "REQBUFS(0)")) {
            *allocated = false;
        } else {
            freed = false;
        }
    }
    return freed;
}

bool StatefulDecoder::close() noexcept {
    if (abandoned_) {
        return false;
    }
    if (fd_ < 0) {
        return closed_;
    }
    if (!device_->given_up()) {
        stream_off();
    }
    // The first export's owner, if the open could not ask (#354 review): only
    // then is it known whether this decoder may close it.
    bool resolved = device_->given_up() || unprobed_export_ < 0 || probe_export_ownership();
    if (resolved && !device_->given_up()) {
        resolved = free_buffers();
    }
    // §9: a call that stalled before or during the STREAMOFFs or the frees,
    // even one that returned late, leaves the decoder unproven, and so does a
    // free the library refused or an export of unknown owner: keep every fd
    // and mapping, and report the teardown unresolved.
    if (device_->given_up() || !resolved) {
        abandoned_ = true;
        return false;
    }
    if (unprobed_export_ >= 0 && !library_owns_exports_) {
        ::close(unprobed_export_);
    }
    unprobed_export_ = -1;
    if (exports_owned_) {
        std::vector<int> closed;
        for (const auto& planes : captures_) {
            for (const Plane& plane : planes) {
                if (plane.fd >= 0 && std::find(closed.begin(), closed.end(), plane.fd) == closed.end()) {
                    closed.push_back(plane.fd);
                    ::close(plane.fd);
                }
            }
        }
    }
    captures_.clear();
    for (const Output& output : outputs_) {
        munmap(output.map, output.length);
        ::close(output.fd);
    }
    outputs_.clear();
    closed_ = device_->close(fd_) == 0;
    fd_ = -1;
    return closed_;
}

bool StatefulDecoder::output_free() const noexcept {
    return std::any_of(outputs_.begin(), outputs_.end(), [](const Output& output) { return !output.queued; });
}

std::uint32_t StatefulDecoder::outputs_queued() const noexcept {
    return static_cast<std::uint32_t>(
        std::count_if(outputs_.begin(), outputs_.end(), [](const Output& output) { return output.queued; }));
}

Io StatefulDecoder::queue_output(std::span<const std::uint8_t> data, std::uint64_t id) {
    const auto found =
        std::find_if(outputs_.begin(), outputs_.end(), [](const Output& output) { return !output.queued; });
    if (found == outputs_.end()) {
        return Io::again;
    }
    if (data.size() > found->length) {
        last_error_ = "access_unit_exceeds_output_buffer";
        return Io::failed;
    }
    if (!data.empty()) {
        std::memcpy(found->map, data.data(), data.size());
    }
    v4l2_plane planes[VIDEO_MAX_PLANES]{};
    planes[0].bytesused = static_cast<std::uint32_t>(data.size());
    v4l2_buffer buffer{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.index = static_cast<std::uint32_t>(found - outputs_.begin());
    buffer.length = 1;
    buffer.m.planes = planes;
    buffer.timestamp.tv_sec = static_cast<decltype(buffer.timestamp.tv_sec)>(id / 1000000U);
    buffer.timestamp.tv_usec = static_cast<decltype(buffer.timestamp.tv_usec)>(id % 1000000U);
    if (xioctl(VIDIOC_QBUF, &buffer) != 0) {
        return errno == EAGAIN ? Io::again : failed("QBUF(OUTPUT)");
    }
    found->queued = true;
    return Io::ok;
}

Io StatefulDecoder::dequeue_output(bool& error_flag) {
    v4l2_plane planes[VIDEO_MAX_PLANES]{};
    v4l2_buffer buffer{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.length = 1;
    buffer.m.planes = planes;
    if (xioctl(VIDIOC_DQBUF, &buffer) != 0) {
        return errno == EAGAIN ? Io::again : failed("DQBUF(OUTPUT)");
    }
    if (buffer.index >= outputs_.size() || !outputs_[buffer.index].queued) {
        last_error_ = "DQBUF(OUTPUT):unknown_buffer";
        return Io::failed;
    }
    outputs_[buffer.index].queued = false;
    error_flag = (buffer.flags & V4L2_BUF_FLAG_ERROR) != 0;
    return Io::ok;
}

Io StatefulDecoder::decoder_stop() {
    v4l2_decoder_cmd command{};
    command.cmd = V4L2_DEC_CMD_STOP;
    return xioctl(VIDIOC_DECODER_CMD, &command) == 0 ? Io::ok : failed("DECODER_CMD(STOP)");
}

Io StatefulDecoder::set_control(std::uint32_t id, std::int32_t value) {
    v4l2_control control{};
    control.id = id;
    control.value = value;
    return xioctl(VIDIOC_S_CTRL, &control) == 0 ? Io::ok : failed("S_CTRL");
}

Io StatefulDecoder::dequeue_event(Event& event) {
    v4l2_event raw{};
    if (xioctl(VIDIOC_DQEVENT, &raw) != 0) {
        return errno == ENOENT || errno == EAGAIN ? Io::again : failed("DQEVENT");
    }
    event = Event{raw.type == V4L2_EVENT_SOURCE_CHANGE, raw.type == V4L2_EVENT_EOS};
    return Io::ok;
}

std::variant<CaptureSetup, Refusal> StatefulDecoder::setup_capture(std::uint32_t extra_buffers,
                                                                   const Reserve& reserve) {
    const auto unusable = [this](const std::string& what) {
        return Refusal{GpuRefusal::layout_unqualified, "pool_check:" + what};
    };
    if (!captures_.empty()) {
        return unusable("capture_already_allocated"); // never a live reallocation (§8)
    }
    v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (!call(VIDIOC_G_FMT, &format, "G_FMT(CAPTURE)")) {
        return missing(last_error_);
    }
    const auto& pix = format.fmt.pix_mp;
    if (pix.num_planes != 2) {
        return unusable("capture_planes");
    }
    CaptureSetup setup;
    setup.pixelformat = fourcc_text(pix.pixelformat);
    setup.colorspace = pix.colorspace;
    setup.ycbcr_enc = pix.ycbcr_enc;
    setup.quantization = pix.quantization;
    if (pix.pixelformat != V4L2_PIX_FMT_NV12M && pix.pixelformat != V4L2_PIX_FMT_NV12) {
        return unusable("capture_format:" + setup.pixelformat);
    }
    setup.pool.fourcc = kFourccNv12;
    setup.pool.coded_width = pix.width;
    setup.pool.coded_height = pix.height;
    v4l2_crop crop{};
    crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(VIDIOC_G_CROP, &crop) != 0) {
        crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (!call(VIDIOC_G_CROP, &crop, "G_CROP(CAPTURE)")) {
            return unusable("crop_unknown");
        }
    }
    if (crop.c.left < 0 || crop.c.top < 0) {
        return unusable("crop");
    }
    setup.pool.visible = Rect{static_cast<std::uint32_t>(crop.c.left), static_cast<std::uint32_t>(crop.c.top),
                              crop.c.width, crop.c.height};
    v4l2_control control{};
    control.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE;
    if (!call(VIDIOC_G_CTRL, &control, "G_CTRL(MIN_BUFFERS)") || control.value <= 0
        || static_cast<std::uint32_t>(control.value) + extra_buffers > kMaxCaptureBuffers) {
        return unusable("min_buffers");
    }
    setup.min_buffers = static_cast<std::uint32_t>(control.value);
    v4l2_requestbuffers request{};
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    request.memory = V4L2_MEMORY_MMAP;
    request.count = setup.min_buffers + extra_buffers;
    setup.pool.requested = request.count;
    if (reserve) {
        // Block-linear NV12 pads both planes: 256 in each direction covers the
        // observed allocations; a larger reported size wins.
        const auto up = [](std::uint64_t value) { return (value + 255) / 256 * 256; };
        std::uint64_t reported = 0;
        for (std::uint32_t plane = 0; plane < pix.num_planes; ++plane) {
            reported += pix.plane_fmt[plane].sizeimage;
        }
        const std::uint64_t padded = up(pix.width) * (up(pix.height) + up((std::uint64_t{pix.height} + 1) / 2));
        if (auto refused = reserve(std::max(reported, padded) * request.count)) {
            return *refused;
        }
    }
    if (!call(VIDIOC_REQBUFS, &request, "REQBUFS(CAPTURE)")) {
        return missing(last_error_);
    }
    capture_allocated_ = request.count != 0;
    // §6: the progress reserve the decoder needs, plus the presenter credits.
    if (request.count < setup.min_buffers + kPresenterCredits || request.count > kMaxCaptureBuffers) {
        return unusable("budget");
    }
    setup.granted = request.count;
    capture_planes_ = pix.num_planes;
    for (std::uint32_t index = 0; index < request.count; ++index) {
        v4l2_plane planes[VIDEO_MAX_PLANES]{};
        v4l2_buffer buffer{};
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = index;
        buffer.length = capture_planes_;
        buffer.m.planes = planes;
        if (!call(VIDIOC_QUERYBUF, &buffer, "QUERYBUF(CAPTURE)")) {
            return missing(last_error_);
        }
        captures_.emplace_back();
        ObservedBuffer observed;
        observed.index = index;
        for (std::uint32_t plane = 0; plane < capture_planes_; ++plane) {
            v4l2_exportbuffer exported{};
            exported.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            exported.index = index;
            exported.plane = plane;
            exported.flags = O_RDONLY | O_CLOEXEC;
            if (!call(VIDIOC_EXPBUF, &exported, "EXPBUF(CAPTURE)")) {
                return missing(last_error_);
            }
            const int owned = own_export(exported.fd);
            if (owned < 0) {
                return missing("dup(CAPTURE):errno=" + std::to_string(errno));
            }
            const auto identity = identity_of(owned);
            Plane record;
            record.fd = owned;
            record.data_offset = planes[plane].data_offset;
            if (identity) {
                record.inode = identity->inode;
                record.size = identity->size;
                // One allocation exported twice: keep one fd (§4 "fds").
                for (const Plane& earlier : captures_.back()) {
                    if (earlier.inode == record.inode && earlier.fd != record.fd) {
                        ::close(record.fd);
                        record.fd = earlier.fd;
                        break;
                    }
                }
            }
            captures_.back().push_back(record);
            if (!identity) {
                return unusable("identity");
            }
            // The offset inside the allocation: plane 0 at its data_offset,
            // later planes at their mem_offset relative to plane 0 (E3).
            const std::uint64_t relative = plane == 0 ? 0
                : std::uint64_t{planes[plane].m.mem_offset} - std::uint64_t{planes[0].m.mem_offset};
            observed.planes.push_back(ObservedPlane{record.fd, record.inode, record.size,
                                                    relative + record.data_offset,
                                                    pix.plane_fmt[plane].bytesperline});
        }
        setup.pool.buffers.push_back(std::move(observed));
    }
    for (std::uint32_t index = 0; index < request.count; ++index) {
        if (queue_capture(index) != Io::ok) {
            return missing(last_error_);
        }
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (!call(VIDIOC_STREAMON, &type, "STREAMON(CAPTURE)")) {
        return missing(last_error_);
    }
    capture_streaming_ = true;
    return setup;
}

Io StatefulDecoder::queue_capture(std::uint32_t index) {
    if (index >= captures_.size()) {
        last_error_ = "QBUF(CAPTURE):unknown_buffer";
        return Io::failed;
    }
    v4l2_plane planes[VIDEO_MAX_PLANES]{};
    v4l2_buffer buffer{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.index = index;
    buffer.length = capture_planes_;
    buffer.m.planes = planes;
    return xioctl(VIDIOC_QBUF, &buffer) == 0 ? Io::ok : failed("QBUF(CAPTURE)");
}

Io StatefulDecoder::dequeue_capture(Dequeued& out) {
    if (!capture_streaming_) {
        return Io::again;
    }
    v4l2_plane planes[VIDEO_MAX_PLANES]{};
    v4l2_buffer buffer{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.length = capture_planes_;
    buffer.m.planes = planes;
    if (xioctl(VIDIOC_DQBUF, &buffer) != 0) {
        // EPIPE: nothing more after LAST until a restart.
        return errno == EAGAIN || errno == EPIPE ? Io::again : failed("DQBUF(CAPTURE)");
    }
    if (buffer.index >= captures_.size()) {
        last_error_ = "DQBUF(CAPTURE):unknown_buffer";
        return Io::failed;
    }
    out = Dequeued{};
    out.index = buffer.index;
    out.timestamp = static_cast<std::uint64_t>(buffer.timestamp.tv_sec) * 1000000U
        + static_cast<std::uint64_t>(buffer.timestamp.tv_usec);
    out.bytesused = planes[0].bytesused;
    out.last = (buffer.flags & V4L2_BUF_FLAG_LAST) != 0;
    out.error = (buffer.flags & V4L2_BUF_FLAG_ERROR) != 0;
    if (out.bytesused != 0) {
        for (std::uint32_t plane = 0; plane < capture_planes_ && plane < captures_[buffer.index].size(); ++plane) {
            out.offsets_moved = out.offsets_moved || planes[plane].data_offset != captures_[buffer.index][plane].data_offset;
        }
    }
    return Io::ok;
}

std::optional<BufferIdentity> StatefulDecoder::recorded(std::uint32_t index) const {
    if (index >= captures_.size() || captures_[index].empty()) {
        return std::nullopt;
    }
    return BufferIdentity{captures_[index].front().inode, captures_[index].front().size};
}

std::optional<PoolIdentities> StatefulDecoder::observe_identities() {
    PoolIdentities identities;
    for (std::uint32_t index = 0; index < captures_.size(); ++index) {
        for (std::uint32_t plane = 0; plane < captures_[index].size(); ++plane) {
            v4l2_exportbuffer exported{};
            exported.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            exported.index = index;
            exported.plane = plane;
            exported.flags = O_RDONLY | O_CLOEXEC;
            if (!call(VIDIOC_EXPBUF, &exported, "EXPBUF(CAPTURE)")) {
                return std::nullopt;
            }
            const auto identity = identity_of(exported.fd);
            // The library's own fd is never ours to close; neither is one we hold.
            const bool held = std::any_of(captures_.begin(), captures_.end(), [&](const auto& planes) {
                return std::any_of(planes.begin(), planes.end(),
                                   [&](const Plane& each) { return each.fd == exported.fd; });
            });
            if (!library_owns_exports_ && !held) {
                ::close(exported.fd);
            }
            if (!identity) {
                return std::nullopt;
            }
            const BufferIdentity observed{identity->inode, identity->size};
            const auto [found, inserted] = identities.emplace(index, observed);
            if (!inserted && !(found->second == observed)) {
                return std::nullopt;
            }
        }
    }
    return identities;
}

bool StatefulDecoder::restart() {
    int output = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    int capture = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (!call(VIDIOC_STREAMOFF, &output, "STREAMOFF(OUTPUT)")
        || !call(VIDIOC_STREAMOFF, &capture, "STREAMOFF(CAPTURE)")) {
        return false;
    }
    capture_streaming_ = false;
    for (Output& each : outputs_) {
        each.queued = false;
    }
    for (std::uint32_t index = 0; index < captures_.size(); ++index) {
        if (queue_capture(index) != Io::ok) {
            return false;
        }
    }
    if (!call(VIDIOC_STREAMON, &capture, "STREAMON(CAPTURE)")
        || !call(VIDIOC_STREAMON, &output, "STREAMON(OUTPUT)")) {
        return false;
    }
    capture_streaming_ = true;
    return true;
}

} // namespace aa::consumer::gpu::v4l2
