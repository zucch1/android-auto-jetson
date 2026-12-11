// SPDX-License-Identifier: GPL-3.0-or-later
// One handle on a stateful V4L2 memory-to-memory video decoder, multiplanar,
// through V4l2Device (public Linux V4L2 UAPI only). The sequence is the one
// the #85 layout probe measured on the Jetson: coded format from ENUM_FMT,
// OUTPUT buffers reached by EXPBUF + mmap, capture set up on SOURCE_CHANGE with
// MMAP buffers exported per plane, drain by an empty OUTPUT buffer, restart by
// STREAMOFF/STREAMON without REQBUFS. Two NVIDIA decoder controls, defined by
// number only, set the input mode (docs/gpu-video.md §8 "Decoder input mode").
#pragma once

#include <aa/consumer/gpu/LayoutAllowlist.hpp>
#include <aa/consumer/gpu/QualifiedOpen.hpp>
#include <aa/consumer/gpu/V4l2Device.hpp>
#include <aa/protocol/Protocol.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace aa::consumer::gpu::v4l2 {

enum class Io : std::uint8_t { ok, again, failed };

struct Event final {
    bool source_change{};
    bool end_of_stream{};
};

struct Dequeued final {
    std::uint32_t index{};
    std::uint64_t timestamp{}; // the id queued with the OUTPUT buffer, in us
    std::uint32_t bytesused{}; // plane 0
    bool last{};
    bool error{};
    bool offsets_moved{}; // a plane's data_offset differs from allocation time
};

// What REQBUFS(CAPTURE) produced, observed per buffer and plane.
struct CaptureSetup final {
    ObservedPool pool{};
    std::uint32_t min_buffers{}; // V4L2_CID_MIN_BUFFERS_FOR_CAPTURE
    std::uint32_t granted{};
    std::string pixelformat{};
    std::uint32_t colorspace{};
    std::uint32_t ycbcr_enc{};
    std::uint32_t quantization{};
};

// What open() asks of the decoder before its buffers exist.
struct InputMode final {
    // Every OUTPUT buffer is one whole access unit: the decoder finishes a
    // picture when its buffer arrives instead of at the next one. A split
    // access unit then decodes to wrong pixels with no error flag.
    bool complete_frames{true};
    // No decoded picture buffer: only for streams proven to come out in decode
    // order with a single reference (DpbVerdict::skippable), else pictures are
    // wrong with no error flag.
    bool disable_dpb{false};
};

enum class ControlResult : std::uint8_t { not_requested, applied, refused };
[[nodiscard]] const char* control_result_name(ControlResult result) noexcept;

struct InputModeResult final {
    ControlResult complete_frames{ControlResult::not_requested};
    ControlResult disable_dpb{ControlResult::not_requested};
    int complete_frames_errno{}; // when refused
    int disable_dpb_errno{};
};

class StatefulDecoder final {
public:
    // Opens `path` non-blocking, picks the coded format the decoder offers for
    // `codec`, sets OUTPUT buffers of at least `output_bytes` (a smaller grant
    // is refused, §13 "Decoder input size"), subscribes SOURCE_CHANGE and EOS,
    // and streams OUTPUT on. `mode` is asked between S_FMT(OUTPUT) and
    // REQBUFS(OUTPUT); a refused control is recorded in input_mode(), never a
    // refusal of the open (the decoder then keeps its default, the hold).
    [[nodiscard]] static std::variant<std::unique_ptr<StatefulDecoder>, Refusal> open(
        std::shared_ptr<V4l2Device> device, const std::string& path, protocol::VideoCodec codec,
        std::uint32_t output_buffers, std::size_t output_bytes, InputMode mode = {});
    ~StatefulDecoder(); // close()
    StatefulDecoder(const StatefulDecoder&) = delete;
    StatefulDecoder& operator=(const StatefulDecoder&) = delete;

    [[nodiscard]] bool output_free() const noexcept;
    [[nodiscard]] std::uint32_t outputs_queued() const noexcept;
    [[nodiscard]] std::size_t output_capacity() const noexcept { return output_capacity_; }
    [[nodiscard]] const InputModeResult& input_mode() const noexcept { return input_mode_; }
    // Copies `data` into a free OUTPUT buffer and queues it with `id` as its
    // timestamp. Empty `data` is the flush buffer (#300). One call is one
    // buffer: `data` is never split, and a unit larger than a buffer fails.
    // With complete frames, `data` must be one whole access unit (parameter
    // sets or a delimiter alone are fine).
    [[nodiscard]] Io queue_output(std::span<const std::uint8_t> data, std::uint64_t id);
    [[nodiscard]] Io dequeue_output(bool& error_flag);
    // V4L2_DEC_CMD_STOP, for the #300 measurement only: the L4T R39.2.2
    // decoder accepts it without flushing. The session never calls it.
    [[nodiscard]] Io decoder_stop();
    // VIDIOC_S_CTRL, for hardware measurements of public controls only.
    [[nodiscard]] Io set_control(std::uint32_t id, std::int32_t value);
    [[nodiscard]] Io dequeue_event(Event& event);

    // After SOURCE_CHANGE: G_FMT, G_CROP, MIN_BUFFERS, REQBUFS of min + extra,
    // QUERYBUF and EXPBUF per plane (fstat inode, lseek size), queue all and
    // STREAMON. Exports the same inode twice are kept once (E3: one fd for
    // both planes).
    // `reserve`, if given, is asked for an upper bound of the pool's bytes
    // before REQBUFS; a refusal allocates nothing.
    using Reserve = std::function<std::optional<Refusal>(std::uint64_t bytes)>;
    [[nodiscard]] std::variant<CaptureSetup, Refusal> setup_capture(std::uint32_t extra_buffers,
                                                                    const Reserve& reserve = {});
    [[nodiscard]] bool capture_streaming() const noexcept { return capture_streaming_; }
    [[nodiscard]] Io dequeue_capture(Dequeued& buffer);
    [[nodiscard]] Io queue_capture(std::uint32_t index);

    // The identity recorded at allocation for `index` (inode and size).
    [[nodiscard]] std::optional<BufferIdentity> recorded(std::uint32_t index) const;
    // Fresh EXPBUF + fstat + lseek of every plane of every index (§8 step 3).
    // Nothing if an export fails or two planes of an index disagree.
    [[nodiscard]] std::optional<PoolIdentities> observe_identities();

    // §8 step 3: STREAMOFF both queues, queue every CAPTURE buffer again (no
    // REQBUFS), STREAMON both.
    [[nodiscard]] bool restart();

    // The CAPTURE exports are now owned (and closed) by a CapturePool.
    void release_exports() noexcept { exports_owned_ = false; }
    // STREAMOFF both, unmap and close OUTPUT, close owned exports and the node.
    // True once the node is closed; false when abandoned or the close failed.
    bool close() noexcept;
    // Keeps every fd and mapping: resources a GPU or a blocked call may still
    // use (§9 "keep unsafe resources"). Nothing more is called on the device.
    void abandon() noexcept { abandoned_ = true; }

    [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

private:
    struct Output {
        int fd{-1};
        void* map{};
        std::size_t length{};
        bool queued{};
    };
    struct Plane {
        int fd{-1};
        std::uint64_t inode{};
        std::uint64_t size{};
        std::uint32_t data_offset{};
    };

    explicit StatefulDecoder(std::shared_ptr<V4l2Device> device) : device_(std::move(device)) {}
    int xioctl(unsigned long request, void* argument);
    bool call(unsigned long request, void* argument, const char* name);
    Io failed(const char* name);
    int set_codec_control(std::uint32_t id, std::int32_t value);
    void stream_off() noexcept;
    // REQBUFS(0) on each allocated queue; false if one was refused.
    [[nodiscard]] bool free_buffers() noexcept;
    // Asks EXPBUF of OUTPUT 0 a second time to learn who owns the exports
    // (library_owns_exports_); false (last_error) when that call fails.
    [[nodiscard]] bool probe_export_ownership() noexcept;
    // An fd this decoder owns for what EXPBUF returned: the export itself, or a
    // duplicate of the library's own fd (-1 with errno if that fails).
    int own_export(int exported) const noexcept;

    const std::shared_ptr<V4l2Device> device_;
    int fd_{-1};
    std::vector<Output> outputs_;
    std::size_t output_capacity_{};
    InputModeResult input_mode_{};
    std::vector<std::vector<Plane>> captures_; // by buffer index
    std::uint32_t capture_planes_{};
    bool capture_streaming_{};
    bool exports_owned_{true};
    // NVIDIA's libv4l2 answers EXPBUF with the fd it keeps for the buffer and
    // closes that fd itself when the node closes. Closing it here as well
    // closed whatever reused the number by then: after zero copy, nvvidconv's
    // buffers in the same process (#354). Every fd kept here is then a dup.
    bool library_owns_exports_{false};
    // The first OUTPUT export of an open whose ownership probe failed (-1:
    // none). close() asks again: it closes the fd only if it is ours, and
    // keeps it, unresolved, while the owner stays unknown.
    int unprobed_export_{-1};
    bool output_allocated_{false};
    bool capture_allocated_{false};
    bool abandoned_{};
    bool closed_{true}; // no node open, or closed
    std::string last_error_;
};

} // namespace aa::consumer::gpu::v4l2
