// SPDX-License-Identifier: GPL-3.0-or-later
// Task 23 consumer-side GStreamer decode helper, adapter-zone implementation.
// This directory (src/consumer/gstreamer_adapter/) is the only place in the
// consumer library that may include GStreamer headers (tests/architecture
// boundary_scan.py adapter zone); include/aa/consumer stays GStreamer-free.
#include <aa/consumer/Decode.hpp>
#include <aa/consumer/gpu/Bitstream.hpp> // DpbVerdict: the zero-copy path's gate
#include <aa/protocol/Messages.hpp> // protocol::valid_video_profile (budget profile)

#include "DecodeSessionState.hpp" // GStreamer-free admission + timestamp state
#ifdef AA_DECODE_HELPER_TEST_CLOCK
#include "DecodeTestAccess.hpp"
#endif
#include "DecodeArrivalProbe.hpp"
#include "DecodeWorker.hpp"
#include "H264UploadColour.hpp"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <utility>

namespace aa::consumer {
namespace {

std::uint64_t steady_ns(DecodeSessionState::Clock::time_point time) noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        time.time_since_epoch()).count());
}

void ensure_gstreamer_initialized() {
    static std::once_flag flag;
    std::call_once(flag, [] { gst_init(nullptr, nullptr); });
}

// Known decoder table and selection policy mirror tools/aa-decode-probe
// (src/discovery.cpp) exactly; consumer_decode_probe cross-checks both at
// runtime. Viability is measured (factory + instantiate + READY transition),
// never assumed from an installed JetPack. requires_nvmm_conversion marks
// NVMM-only decoder output: nvv4l2decoder emits only
// video/x-raw(memory:NVMM) (task-9 element inspection), so its usable path
// additionally needs the runtime-detected NVMM conversion element.
struct KnownDecoder final {
    const char* element;
    bool hardware;
    bool requires_nvmm_conversion;
};

constexpr KnownDecoder kKnownDecoders[] = {
    {"nvv4l2decoder", true, true},
    {"openh264dec", false, false},
    {"avdec_h264", false, false},
    {"nvh264dec", true, false},
};

constexpr const char* kNvmmConversionElement = "nvvidconv";
constexpr const char* kDisableDpbProperty = "disable-dpb";

const char* codec_caps(protocol::VideoCodec codec) {
    switch (codec) {
    case protocol::VideoCodec::h264: return "video/x-h264";
    case protocol::VideoCodec::h265: return "video/x-h265";
    case protocol::VideoCodec::vp9: return "video/x-vp9";
    case protocol::VideoCodec::av1: return "video/x-av1";
    }
    return "video/unknown";
}
const char* codec_parser(protocol::VideoCodec codec) {
    switch (codec) {
    case protocol::VideoCodec::h264: return "h264parse";
    case protocol::VideoCodec::h265: return "h265parse";
    case protocol::VideoCodec::vp9: return "vp9parse";
    case protocol::VideoCodec::av1: return "av1parse";
    }
    return "unknownparse";
}
bool accepts_codec(const char* element, protocol::VideoCodec codec) {
    auto* factory = gst_element_factory_find(element);
    if (!factory) { return false; }
    auto* desired = gst_caps_from_string(codec_caps(codec));
    bool accepts = false;
    for (auto* item = gst_element_factory_get_static_pad_templates(factory); item; item = item->next) {
        auto* pad = static_cast<GstStaticPadTemplate*>(item->data);
        if (pad->direction != GST_PAD_SINK) { continue; }
        auto* caps = gst_static_pad_template_get_caps(pad);
        accepts = accepts || gst_caps_can_intersect(caps, desired);
        gst_caps_unref(caps);
    }
    gst_caps_unref(desired);
    gst_object_unref(factory);
    return accepts;
}


[[nodiscard]] BackendCandidate probe_candidate(const KnownDecoder& known) {
    BackendCandidate candidate;
    candidate.element = known.element;
    candidate.hardware = known.hardware;
    candidate.requires_nvmm_conversion = known.requires_nvmm_conversion;

    GstElementFactory* factory = gst_element_factory_find(known.element);
    if (factory == nullptr) {
        candidate.available = false;
        candidate.viable = false;
        candidate.cause = "Element not found in GStreamer registry";
        return candidate;
    }
    gst_object_unref(factory);
    candidate.available = true;

    GstElement* element = gst_element_factory_make(known.element, "aa_consumer_probe");
    if (element == nullptr) {
        candidate.viable = false;
        candidate.cause = "Failed to instantiate element";
        return candidate;
    }
    const GstStateChangeReturn state = gst_element_set_state(element, GST_STATE_READY);
    if (state == GST_STATE_CHANGE_FAILURE) {
        candidate.viable = false;
        candidate.cause = "Failed to transition to GST_STATE_READY";
        gst_element_set_state(element, GST_STATE_NULL);
        gst_object_unref(element);
        return candidate;
    }
    gst_element_set_state(element, GST_STATE_NULL);
    gst_object_unref(element);
    candidate.viable = true;
    candidate.cause = "Instantiated and transitioned to READY successfully";
    return candidate;
}

[[nodiscard]] std::string nvidia_disable_cause(const std::vector<BackendCandidate>& backends) {
    std::string cause = "disabled:";
    bool first = true;
    for (const auto& candidate : backends) {
        if (!candidate.hardware) {
            continue;
        }
        if (!first) {
            cause += ";";
        }
        first = false;
        cause += " " + candidate.element + " " + (candidate.available ? "not viable" : "absent")
               + " (" + candidate.cause + ")";
    }
    return cause;
}

} // namespace

void apply_output_path_policy(BackendCandidate& candidate, bool nvmm_conversion_available) {
    if (!candidate.viable || !candidate.requires_nvmm_conversion || nvmm_conversion_available) {
        return;
    }
    candidate.viable = false;
    candidate.cause = "NVMM output path incomplete: " + std::string{kNvmmConversionElement}
        + " unavailable; decoder READY-viable but unusable without the NVMM conversion";
}

BackendSelection select_backend(const DecodeReport& report, DecodeBackend request) {
    BackendSelection selection;
    const BackendCandidate* chosen = nullptr;
    if (request != DecodeBackend::software) {
        for (const auto& candidate : report.backends) {
            if (candidate.hardware && candidate.viable) {
                chosen = &candidate;
                break;
            }
        }
    }
    if (chosen == nullptr && request != DecodeBackend::nvidia) {
        for (const auto& candidate : report.backends) {
            if (!candidate.hardware && candidate.viable) {
                chosen = &candidate;
                break;
            }
        }
    }
    if (chosen == nullptr) {
        selection.usable = false;
        selection.nvidia_cause = (request == DecodeBackend::software)
            ? "disabled: software backend explicitly requested"
            : nvidia_disable_cause(report.backends);
        return selection;
    }
    selection.element = chosen->element;
    selection.hardware = chosen->hardware;
    selection.nvidia_enabled = chosen->hardware;
    if (chosen->hardware) {
        selection.nvidia_cause = "enabled: " + chosen->element
            + " runtime-detected with a complete usable output path (task-9 reduced scope: no "
              "decode latency budget claim attached)";
    } else if (request == DecodeBackend::software) {
        selection.nvidia_cause = "disabled: software backend explicitly requested";
    } else {
        selection.nvidia_cause = nvidia_disable_cause(report.backends);
    }
    return selection;
}

struct DecodeHelper::Impl final {
    DecodeReport report{};
    protocol::VideoProfile caps{};
    FrameCallback on_frame{};
    std::function<void(DecodedFrame&&)> on_worker_frame{};
    DecodeCompletionObserver on_completion{};
    std::uint64_t session_ns{};
    std::uint64_t frame_duration_ns{};
#ifdef AA_DECODE_HELPER_TEST_CLOCK
    DecodeHelper::Now clock_fn{DecodeSessionState::Clock::now};
    [[nodiscard]] DecodeSessionState::Clock::time_point now() const { return clock_fn(); }
#else
    [[nodiscard]] static DecodeSessionState::Clock::time_point now() noexcept {
        return DecodeSessionState::Clock::now();
    }
#endif

    GstElement* pipeline{nullptr};
    GstElement* appsrc{nullptr};
    GstElement* appsink{nullptr};
    GstBus* bus{nullptr};
    GstPad* arrival_pad{nullptr};
    gulong arrival_probe{};
    DecodeArrivalObserver arrivals{};
    bool gpu_upload{};
    std::mutex upload_caps_mutex;
    bool upload_nvdec{};
    bool upload_nvvidconv{};
    std::optional<UploadColour> parser_colour;
    std::optional<UploadColour> sps_colour;
    std::optional<UploadColour> decoder_colour;
    std::optional<UploadColour> resolved_colour;
    bool colour_pending{true};
    std::optional<DecodeColourDisagreement> colour_disagreement;
    std::optional<ErrorCode> upload_caps_error;
    std::string upload_caps_error_detail;

    core::Result<void> check_upload_sps(std::span<const std::uint8_t> payload) {
        std::string detail;
        const auto colour = upload_h264::annex_b_colour(payload, detail);
        if (!colour) { return fail_terminal(colour.error().code(), std::move(detail)); }
        if (!colour.value()) { return {}; }
        const std::lock_guard lock(upload_caps_mutex);
        // Colour changes need per-picture identity while old frames are in flight.
        if (sps_colour && *sps_colour != *colour.value()) {
            return fail_terminal(ErrorCode::colour_unsupported,
                "H.264 SPS VUI changed (" + sps_colour->describe() + " -> " +
                colour.value()->describe() + ")");
        }
        colour_pending |= !sps_colour.has_value();
        sps_colour = colour.value();
        return {};
    }

    // Resolve metadata when the first buffer for the caps reaches the decoder
    // output. Initial parser caps can arrive before the stream description.
    void resolve_upload_caps() {
        colour_pending = false;
        if (!decoder_colour) {
            upload_caps_error = ErrorCode::codec_unsupported;
            upload_caps_error_detail = "decoder caps: missing before decoded buffer";
            return;
        }
        if (!parser_colour) {
            upload_caps_error = ErrorCode::colour_unsupported;
            upload_caps_error_detail = "parser caps: missing before decoded buffer";
            return;
        }
        const auto colour = resolve_upload_colour(sps_colour.value_or(UploadColour{}),
            *parser_colour, *decoder_colour, upload_nvdec, upload_nvvidconv,
            colour_disagreement, upload_caps_error_detail);
        if (!colour) {
            upload_caps_error = colour.error().code();
        } else if (resolved_colour &&
                   (resolved_colour->colour.matrix != colour.value().colour.matrix ||
                    resolved_colour->colour.range != colour.value().colour.range ||
                    resolved_colour->chroma != colour.value().chroma)) {
            upload_caps_error = ErrorCode::colour_unsupported;
            upload_caps_error_detail = "effective colour changed (" + resolved_colour->describe() +
                " -> " + colour.value().describe() + "), parser caps: " + parser_colour->describe() +
                ", decoder caps: " + decoder_colour->describe();
        } else {
            resolved_colour = colour.value();
        }
    }

    GstPadProbeReturn check_upload_caps(GstPadProbeInfo* probe, bool encoded) {
        if ((GST_PAD_PROBE_INFO_TYPE(probe) &
             (GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST)) != 0) {
            std::lock_guard lock(upload_caps_mutex);
            if (!encoded && !upload_caps_error && colour_pending) { resolve_upload_caps(); }
            return upload_caps_error ? GST_PAD_PROBE_DROP : GST_PAD_PROBE_OK;
        }
        auto* event = GST_PAD_PROBE_INFO_EVENT(probe);
        if (GST_EVENT_TYPE(event) != GST_EVENT_CAPS) { return GST_PAD_PROBE_OK; }
        GstCaps* observed = nullptr;
        gst_event_parse_caps(event, &observed);
        const auto* structure = gst_caps_get_structure(observed, 0);
        const std::lock_guard lock(upload_caps_mutex);
        if (upload_caps_error) { return GST_PAD_PROBE_DROP; }
        const std::string_view source = encoded ? "parser caps: " : "decoder caps: ";
        auto bit_depth_error = upload_bit_depth_error(structure);
        if (!encoded && !gst_structure_get_string(structure, "format")) {
            bit_depth_error = "missing raw video format";
        }
        if (bit_depth_error) {
            upload_caps_error = ErrorCode::codec_unsupported;
            upload_caps_error_detail = std::string{source} + *bit_depth_error;
            return GST_PAD_PROBE_DROP;
        }
        std::string detail;
        const auto colour = upload_colour(structure, detail);
        if (!colour) {
            upload_caps_error = colour.error().code();
            upload_caps_error_detail = std::string{source} + detail;
            return GST_PAD_PROBE_DROP;
        }
        auto& previous = encoded ? parser_colour : decoder_colour;
        colour_pending |= previous != colour.value();
        previous = colour.value();
        return GST_PAD_PROBE_OK;
    }

    // GStreamer-free session state: timestamp/byte admission plus the
    // bounded-age correlation lifecycle (pending map + awaiting_idr resync).
    DecodeSessionState session{};
    bool eos_sent{false};
    bool eos_drained{false};

    // The decoder of the running pipeline, and how to build it again.
    std::string decoder_name{};
    bool decoder_nvmm{};
    GstElement* dpb_decoder{nullptr}; // set only when it can switch its DPB off
    bool decoder_fed{};
    bool dpb_needed{};   // a parameter set since the DPB went off needs it
    bool dpb_draining{}; // the old stream has ended, the restart is due

    void set_source_caps(GstElement* source) const {
        GstCaps* src_caps = gst_caps_new_simple(codec_caps(caps.codec),
                                                "width", G_TYPE_INT, static_cast<int>(caps.width),
                                                "height", G_TYPE_INT, static_cast<int>(caps.height),
                                                "framerate", GST_TYPE_FRACTION,
                                                static_cast<int>(caps.fps), 1,
                                                nullptr);
        if (caps.codec == protocol::VideoCodec::h264 || caps.codec == protocol::VideoCodec::h265) {
            gst_caps_set_simple(src_caps, "stream-format", G_TYPE_STRING, "byte-stream", "alignment", G_TYPE_STRING, "au", nullptr);
        }
        gst_app_src_set_caps(GST_APP_SRC(source), src_caps);
        gst_caps_unref(src_caps);
    }

    // The decoder reads `disable-dpb` when its caps arrive, and h264parse passes
    // the source's caps on before any buffer. The source therefore gets its caps
    // here, once the first unit has settled the property for the pipeline. When
    // a later IDR brings parameter sets that need the buffer, the old stream is
    // ended, pump() delivers its pictures, and the pipeline is built again.
    [[nodiscard]] core::Result<void> prepare_dpb(const ipc::VideoAccessUnit& unit) {
        if (dpb_decoder == nullptr || (decoder_fed && report.decoder_dpb != DecoderDpb::disabled)) {
            return {};
        }
        const auto info = gpu::inspect_access_unit(caps.codec, unit.payload);
        const bool skippable = info.dpb == gpu::DpbVerdict::skippable;
        if (decoder_fed) {
            const bool sets = info.has_sps || (caps.codec == protocol::VideoCodec::h265 && info.has_pps);
            dpb_needed = dpb_needed || (sets && !skippable);
            // A new decoder can only start on an IDR that carries its SPS.
            const bool restart = unit.idr && info.has_sps;
            if (!dpb_draining && !(dpb_needed && restart)) { return {}; }
            if (!dpb_draining) {
                // The old decoder gives up every picture it still holds.
                if (gst_app_src_end_of_stream(GST_APP_SRC(appsrc)) != GST_FLOW_OK) {
                    return fail_terminal(ErrorCode::channel_decode_failed);
                }
                dpb_draining = true;
            }
            if (session.pending_count() != 0) { return Error{ErrorCode::ipc_queue_full}; }
            if (!restart) { return Error{ErrorCode::ipc_consumer_rejected}; } // the IDR was dropped
            release();
            {
                const std::lock_guard lock(upload_caps_mutex);
                parser_colour.reset();
                decoder_colour.reset();
                colour_pending = true;
            }
            if (!build_pipeline(decoder_name, decoder_nvmm)) {
                return fail_terminal(ErrorCode::channel_decode_failed);
            }
        }
        g_object_set(dpb_decoder, kDisableDpbProperty, skippable ? TRUE : FALSE, nullptr);
        report.decoder_dpb = skippable ? DecoderDpb::disabled : DecoderDpb::kept;
        set_source_caps(appsrc);
        return {};
    }

    ~Impl() { release(); }

    void release() noexcept {
        if (pipeline != nullptr) {
            gst_element_set_state(pipeline, GST_STATE_NULL);
        }
        // Streaming is stopped before removing the probe or clearing its data.
        // No observer lock is held across any GStreamer operation.
        if (arrival_pad != nullptr) {
            if (arrival_probe != 0) {
                gst_pad_remove_probe(arrival_pad, arrival_probe);
            }
            gst_object_unref(arrival_pad);
            arrival_pad = nullptr;
            arrival_probe = 0;
        }
        arrivals.clear();
        if (bus != nullptr) {
            gst_object_unref(bus);
            bus = nullptr;
        }
        if (pipeline != nullptr) {
            gst_object_unref(pipeline);
            pipeline = nullptr;
        }
        appsrc = nullptr;
        appsink = nullptr;
        dpb_decoder = nullptr;
        decoder_fed = false;
        dpb_needed = false;
        dpb_draining = false;
        session.clear_correlations();
    }

    void refresh_loss_report() noexcept {
        report.frames_lost_retention = session.frames_lost_retention;
        report.frames_lost_capacity = session.frames_lost_capacity;
        report.frames_lost_eos = session.frames_lost_eos;
        report.frames_lost_close = session.frames_lost_close;
        report.frames_discarded_awaiting_idr = session.frames_discarded_awaiting_idr;
        report.awaiting_idr = session.awaiting_idr;
    }

    [[nodiscard]] core::Result<void> check_pump(DecodeSessionState::Clock::time_point at) {
        auto status = session.check_pump(at);
        // Keep even a previously retained report reference current when pump
        // observes loss or an accepted recovery IDR clears awaiting_idr.
        refresh_loss_report();
        return status;
    }

    [[nodiscard]] core::Result<void> fail_terminal(ErrorCode code) noexcept {
        session.latch_terminal(code);
        return core::Result<void>{Error{code}};
    }

    [[nodiscard]] Error fail_terminal(ErrorCode code, std::string detail) {
        report.upload_error_detail = std::make_shared<const std::string>(std::move(detail));
        session.latch_terminal(code);
        return Error{code};
    }

    // Called by the decode owner while holding upload_caps_mutex.
    [[nodiscard]] core::Result<void> upload_caps_status() {
        if (colour_disagreement && !report.upload_colour_disagreement) {
            report.upload_colour_disagreement =
                std::make_shared<const DecodeColourDisagreement>(*colour_disagreement);
        }
        if (upload_caps_error) { return fail_terminal(*upload_caps_error, upload_caps_error_detail); }
        return {};
    }

    [[nodiscard]] core::Result<void> bus_error() {
        if (gpu_upload) {
            std::lock_guard lock(upload_caps_mutex);
            if (auto status = upload_caps_status(); !status) { return status; }
        }
        if (bus == nullptr) {
            return core::Result<void>{};
        }
        GstMessage* message = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
        if (message == nullptr) {
            return core::Result<void>{};
        }
        GError* error = nullptr;
        gchar* debug = nullptr;
        gst_message_parse_error(message, &error, &debug);
        if (error != nullptr) {
            g_error_free(error);
        }
        g_free(debug);
        gst_message_unref(message);
        return fail_terminal(ErrorCode::channel_decode_failed);
    }

    // appsrc -> h264parse -> decoder [-> nvvidconv when the decoder output is
    // NVMM-only] -> videoconvert -> appsink(I420). Fails (and releases
    // everything) when any element is missing, the link fails or PLAYING is
    // refused, so callers can record the cause and retry another backend.
    [[nodiscard]] core::Result<void> build_pipeline(const std::string& decoder_element,
                                                    bool needs_nvmm_conversion);
};

DecodeHelper::DecodeHelper(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

DecodeHelper::DecodeHelper(std::unique_ptr<Worker> worker) noexcept : worker_(std::move(worker)) {}

#ifdef AA_DECODE_HELPER_TEST_CLOCK
bool DecodeHelperTestAccess::sample_arrived(DecodeHelper& helper, std::uint64_t pts) {
    return helper.impl_->arrivals.has_observation(pts);
}

void DecodeHelperTestAccess::post_pipeline_error(DecodeHelper& helper) {
    GError* error = g_error_new_literal(GST_STREAM_ERROR, GST_STREAM_ERROR_FAILED, "injected");
    gst_element_post_message(helper.impl_->pipeline,
        gst_message_new_error(GST_OBJECT(helper.impl_->pipeline), error, "test"));
    g_error_free(error);
}
#endif

DecodeHelper::~DecodeHelper() = default;

DecodeHelper::DecodeHelper(DecodeHelper&& other) noexcept = default;

DecodeHelper& DecodeHelper::operator=(DecodeHelper&& other) noexcept = default;

DecodeReport DecodeHelper::probe_backends(protocol::VideoCodec codec) {
    return probe_backends_local(codec, {}).value();
}

std::optional<DecodeReport> DecodeHelper::probe_backends_local(protocol::VideoCodec codec,
                                                              const OpenProgress& progress) {
    ensure_gstreamer_initialized();
    if (progress && !progress()) { return std::nullopt; }
    DecodeReport report;
    report.codec = codec;
    for (const auto* name : {"appsrc", codec_parser(codec), "videoconvert", "appsink"}) {
        auto* factory = gst_element_factory_find(name);
        if (factory) { gst_object_unref(factory); }
        else {
            report.software_path_available = false;
            report.software_path_cause += std::string{name} + " absent; ";
        }
    }

    if (progress && !progress()) { return std::nullopt; }
    const BackendCandidate conversion =
        probe_candidate(KnownDecoder{kNvmmConversionElement, false, false});
    report.nvmm_conversion_available = conversion.available && conversion.viable;
    report.nvmm_conversion_cause = conversion.cause;

    std::vector<KnownDecoder> known;
    switch (codec) {
    case protocol::VideoCodec::h264: known.assign(std::begin(kKnownDecoders),std::end(kKnownDecoders)); break;
    case protocol::VideoCodec::h265: known = {{"nvv4l2decoder",true,true},{"avdec_h265",false,false}}; break;
    case protocol::VideoCodec::vp9: known = {{"nvv4l2decoder",true,true},{"vp9dec",false,false},{"avdec_vp9",false,false}}; break;
    case protocol::VideoCodec::av1: known = {{"nvv4l2decoder",true,true},{"dav1ddec",false,false},{"av1dec",false,false}}; break;
    }
    for (const auto& entry : known) {
        if (progress && !progress()) { return std::nullopt; }
        BackendCandidate candidate = probe_candidate(entry);
        if (candidate.available && !accepts_codec(entry.element,codec)) {
            candidate.viable = false;
            candidate.cause = "installed element sink caps do not accept " + std::string{protocol::codec_name(codec)};
        }
        apply_output_path_policy(candidate, report.nvmm_conversion_available);
        report.backends.push_back(std::move(candidate));
    }

    const BackendSelection selection = select_backend(report, DecodeBackend::automatic);
    report.nvidia_enabled = selection.nvidia_enabled;
    report.nvidia_cause = selection.nvidia_cause;
    return report;
}

core::Result<void> DecodeHelper::Impl::build_pipeline(const std::string& decoder_element,
                                                      bool needs_nvmm_conversion) {
    GstElement* pipeline = gst_pipeline_new("aa_consumer_decode");
    GstElement* source = gst_element_factory_make("appsrc", "src");
    GstElement* parser = gst_element_factory_make(codec_parser(caps.codec), "parser");
    GstElement* decoder = gst_element_factory_make(decoder_element.c_str(), "decoder");
    GstElement* nvmm_convert =
        needs_nvmm_conversion ? gst_element_factory_make(kNvmmConversionElement, "nvmm_convert")
                              : nullptr;
    GstElement* convert = gpu_upload ? nullptr : gst_element_factory_make("videoconvert", "convert");
    GstElement* sink = gst_element_factory_make("appsink", "sink");
    const bool complete = pipeline != nullptr && source != nullptr && parser != nullptr
        && decoder != nullptr && (gpu_upload || convert != nullptr) && sink != nullptr
        && (!needs_nvmm_conversion || nvmm_convert != nullptr);
    if (!complete) {
        if (pipeline != nullptr) {
            gst_object_unref(pipeline);
        }
        if (source != nullptr) {
            gst_object_unref(source);
        }
        if (parser != nullptr) {
            gst_object_unref(parser);
        }
        if (decoder != nullptr) {
            gst_object_unref(decoder);
        }
        if (nvmm_convert != nullptr) {
            gst_object_unref(nvmm_convert);
        }
        if (convert != nullptr) {
            gst_object_unref(convert);
        }
        if (sink != nullptr) {
            gst_object_unref(sink);
        }
        return core::Result<void>{Error{ErrorCode::channel_decode_failed}};
    }

    g_object_set(source,
                 "format", GST_FORMAT_TIME,
                 "is-live", FALSE,
                 "block", FALSE,
                 nullptr);
    if ((caps.codec == protocol::VideoCodec::h264 || caps.codec == protocol::VideoCodec::h265) &&
        g_object_class_find_property(G_OBJECT_GET_CLASS(decoder), kDisableDpbProperty) != nullptr) {
        dpb_decoder = decoder; // prepare_dpb() gives the source its caps
    } else {
        set_source_caps(source);
    }

    GstCaps* sink_caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "I420", nullptr);
    g_object_set(sink,
                 "emit-signals", FALSE,
                 "sync", FALSE,
                 "max-buffers", 10,
                 "drop", FALSE,
                 "caps", sink_caps,
                 nullptr);
    gst_caps_unref(sink_caps);

    if (gpu_upload) {
        gst_bin_add_many(GST_BIN(pipeline), source, parser, decoder, sink, nullptr);
        if (nvmm_convert) { gst_bin_add(GST_BIN(pipeline), nvmm_convert); }
        auto* parser_pad = gst_element_get_static_pad(parser, "src");
        auto* decoder_pad = gst_element_get_static_pad(decoder, "src");
        constexpr auto caps_and_buffers = static_cast<GstPadProbeType>(
            GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST);
        gst_pad_add_probe(parser_pad, caps_and_buffers,
            [](GstPad*, GstPadProbeInfo* probe, gpointer data) {
                return static_cast<Impl*>(data)->check_upload_caps(probe, true);
            }, this, nullptr);
        gst_pad_add_probe(decoder_pad, caps_and_buffers,
            [](GstPad*, GstPadProbeInfo* probe, gpointer data) {
                return static_cast<Impl*>(data)->check_upload_caps(probe, false);
            }, this, nullptr);
        gst_object_unref(parser_pad);
        gst_object_unref(decoder_pad);
    } else if (needs_nvmm_conversion) {
        gst_bin_add_many(GST_BIN(pipeline), source, parser, decoder, nvmm_convert, convert, sink,
                         nullptr);
    } else {
        gst_bin_add_many(GST_BIN(pipeline), source, parser, decoder, convert, sink, nullptr);
    }
    const bool linked = gpu_upload
        ? (nvmm_convert ? gst_element_link_many(source, parser, decoder, nvmm_convert, sink, nullptr)
                        : gst_element_link_many(source, parser, decoder, sink, nullptr))
        : needs_nvmm_conversion
        ? gst_element_link_many(source, parser, decoder, nvmm_convert, convert, sink, nullptr)
        : gst_element_link_many(source, parser, decoder, convert, sink, nullptr);
    if (!linked) {
        dpb_decoder = nullptr;
        gst_object_unref(pipeline);
        return core::Result<void>{Error{ErrorCode::channel_decode_failed}};
    }

    this->pipeline = pipeline;
    this->appsrc = source;
    this->appsink = sink;
    this->upload_nvvidconv = needs_nvmm_conversion;
    decoder_name = decoder_element;
    decoder_nvmm = needs_nvmm_conversion;
    this->bus = gst_element_get_bus(pipeline);
    arrival_pad = gst_element_get_static_pad(sink, "sink");
    if (arrival_pad != nullptr) {
        arrival_probe = gst_pad_add_probe(arrival_pad, kDecodeArrivalProbeTypes,
                                         observe_decode_arrival, &arrivals, nullptr);
    }
    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        release();
        return core::Result<void>{Error{ErrorCode::channel_decode_failed}};
    }
    return core::Result<void>{};
}

#ifdef AA_DECODE_HELPER_TEST_CLOCK
core::Result<DecodeHelper> DecodeHelper::open(DecodeConfig config) {
    return open_with_clock(std::move(config), DecodeSessionState::Clock::now);
}

core::Result<DecodeHelper> DecodeHelper::open_with_clock(DecodeConfig config, Now now,
                                                        const DecodeWorkerTestHooks* hooks) {
    if (config.execution == DecodeExecution::worker) {
        return Worker::open(std::move(config), [now = std::move(now)](DecodeConfig backend,
                                                                  const OpenProgress& progress) {
            return open_local(std::move(backend), now, progress);
        }, hooks);
    }
    return open_local(std::move(config), std::move(now));
}

core::Result<DecodeHelper> DecodeHelper::open_local(DecodeConfig config, Now now,
                                                   const OpenProgress& progress,
                                                   bool allow_software_upload) {
#else
core::Result<DecodeHelper> DecodeHelper::open(DecodeConfig config) {
    if (config.execution == DecodeExecution::worker) {
        return Worker::open(std::move(config), open_local);
    }
    return open_local(std::move(config));
}

core::Result<DecodeHelper> DecodeHelper::open_local(DecodeConfig config,
                                                   const OpenProgress& progress) {
#endif
    ensure_gstreamer_initialized();

    if (!protocol::valid_video_profile(config.caps)) {
        return Error{ErrorCode::channel_caps_unsupported};
    }
    auto detected = probe_backends_local(config.caps.codec, progress);
    if (!detected) { return Error{ErrorCode::cancelled}; }
    DecodeReport report = std::move(*detected);
    if (!report.software_path_available) { return Error{ErrorCode::channel_decode_unavailable}; }
    report.requested = config.backend;
    report.execution = config.execution;

    BackendSelection selection = select_backend(report, config.backend);
#ifdef AA_DECODE_HELPER_TEST_CLOCK
    const bool require_nvdec = config.gpu_upload && !allow_software_upload;
#else
    const bool require_nvdec = config.gpu_upload;
#endif
    if (require_nvdec) {
        const bool nvdec = std::any_of(report.backends.begin(), report.backends.end(),
            [](const auto& backend) { return backend.element == "nvv4l2decoder" && backend.viable; });
        if (config.backend != DecodeBackend::nvidia || !nvdec) {
            return Error{ErrorCode::channel_decode_unavailable};
        }
        selection.element = "nvv4l2decoder";
    }
    if (!selection.usable) {
        return core::Result<DecodeHelper>{Error{ErrorCode::channel_decode_unavailable}};
    }

    auto impl = std::make_unique<Impl>();
    impl->caps = config.caps;
    impl->gpu_upload = config.gpu_upload;
    impl->upload_nvdec = require_nvdec;
    impl->on_frame = std::move(config.on_frame);
    impl->on_completion = std::move(config.on_completion);
#ifdef AA_DECODE_HELPER_TEST_CLOCK
    impl->clock_fn = std::move(now);
#endif
    impl->session_ns = steady_ns(impl->now());
    impl->frame_duration_ns = 1'000'000'000ULL / static_cast<std::uint64_t>(config.caps.fps);

    const auto needs_nvmm_conversion = [&](const std::string& element) {
        for (const auto& candidate : report.backends) {
            if (candidate.element == element) {
                return candidate.requires_nvmm_conversion;
            }
        }
        return false;
    };

    if (progress && !progress()) { return Error{ErrorCode::cancelled}; }
    std::string nvidia_cause = selection.nvidia_cause;
    auto built = impl->build_pipeline(selection.element, needs_nvmm_conversion(selection.element));
    if (!built.has_value()) {
        for (auto& candidate : report.backends) {
            if (candidate.element == selection.element) {
                candidate.viable = false;
                candidate.cause = "full output path could not be constructed or started; disabled";
            }
        }
        if (config.backend != DecodeBackend::automatic || !selection.hardware) {
            // Explicit requests never silently downgrade; automatic only falls
            // back from a hardware candidate whose full path failed.
            return core::Result<DecodeHelper>{Error{ErrorCode::channel_decode_failed}};
        }
        nvidia_cause = "disabled: " + selection.element
            + " full output path could not be constructed or started; software backend selected "
              "(functional fallback only, not qualified - task-9 reduced scope)";
        selection = select_backend(report, DecodeBackend::software);
        if (!selection.usable) {
            return core::Result<DecodeHelper>{Error{ErrorCode::channel_decode_unavailable}};
        }
        if (progress && !progress()) { return Error{ErrorCode::cancelled}; }
        built = impl->build_pipeline(selection.element, needs_nvmm_conversion(selection.element));
        if (!built.has_value()) {
            return core::Result<DecodeHelper>{Error{ErrorCode::channel_decode_failed}};
        }
    }

    report.selected_element = selection.element;
    report.nvidia_enabled = selection.hardware;
    report.nvidia_cause = nvidia_cause;
    if (selection.hardware && impl->dpb_decoder == nullptr &&
        (config.caps.codec == protocol::VideoCodec::h264 || config.caps.codec == protocol::VideoCodec::h265)) {
        report.decoder_dpb = DecoderDpb::no_control;
    }
    impl->report = std::move(report);
    return core::Result<DecodeHelper>{DecodeHelper{std::move(impl)}};
}

core::Result<void> DecodeHelper::submit(const ipc::VideoAccessUnit& access_unit) {
    if (worker_) { return worker_->submit(access_unit); }
    return submit_local(access_unit, access_unit.payload.size());
}

core::Result<void> DecodeHelper::submit_local(const ipc::VideoAccessUnit& access_unit,
                                              std::size_t payload_size,
                                              DecodeSessionState::Clock::duration handoff_age) {
    if (!impl_ || impl_->pipeline == nullptr) {
        return core::Result<void>{Error{ErrorCode::invalid_argument}};
    }
    if (impl_->session.terminal()) {
        return core::Result<void>{Error{impl_->session.terminal_error.value()}};
    }
    if (impl_->eos_sent) {
        return core::Result<void>{Error{ErrorCode::invalid_argument}};
    }
    if (payload_size == 0) {
        return core::Result<void>{Error{ErrorCode::invalid_argument}};
    }
    // Pre-push admission (DecodeSessionState): bounded-age correlations expire
    // at entry and resync at an IDR, a byte-admissible submission meeting a
    // saturated pending set invalidates it instead of wedging submit() on a
    // forever ipc_queue_full, non-IDR AUs are discarded with
    // ipc_consumer_rejected while awaiting_idr ("discard this AU and resume at
    // an IDR" - NOT retryable queue-full), and only then the unchanged
    // timestamp + byte admission runs (a recovery IDR is still subject to it).
    // All checks run before any buffer is allocated or pushed, and a rejected
    // AU acquires no correlation mapping and does not consume its timestamp
    // (byte rejections retry with the same timestamp after a drain).
    const DecodeSessionState::Clock::time_point now = impl_->now();
    if (auto admitted = impl_->session.admit_submission(
            FeedLoad{gst_app_src_get_current_level_bytes(GST_APP_SRC(impl_->appsrc)),
                     payload_size},
            access_unit.timestamp_ns, access_unit.idr, now);
        !admitted.has_value()) {
        // Submit-side expiry/capacity loss counts are visible on a held report.
        impl_->refresh_loss_report();
        return admitted;
    }
    impl_->refresh_loss_report();
    if (auto failed = impl_->bus_error(); !failed.has_value()) {
        return failed;
    }
    if (impl_->gpu_upload && impl_->caps.codec == protocol::VideoCodec::h264) {
        // appsrc receives Annex B even if h264parse later negotiates AVC.
        if (const auto status = impl_->check_upload_sps(access_unit.payload); !status) {
            return status;
        }
    }
    if (const auto status = impl_->prepare_dpb(access_unit); !status) { return status; }

    GstBuffer* buffer = gst_buffer_new_allocate(nullptr, access_unit.payload.size(), nullptr);
    if (buffer == nullptr) {
        return impl_->fail_terminal(ErrorCode::channel_decode_failed);
    }
    gst_buffer_fill(buffer, 0, access_unit.payload.data(), access_unit.payload.size());
    GST_BUFFER_PTS(buffer) = static_cast<GstClockTime>(access_unit.timestamp_ns);
    GST_BUFFER_DTS(buffer) = static_cast<GstClockTime>(access_unit.timestamp_ns);
    GST_BUFFER_DURATION(buffer) = static_cast<GstClockTime>(impl_->frame_duration_ns);
    if (impl_->session.awaiting_idr) {
        // A recovery AU is discontinuous with everything decoded before the
        // resync; flag the gap instead of relabeling frames or resetting the
        // timestamp high-water mark (no backend switch, no pipeline rebuild).
        GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DISCONT);
    }

    const GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(impl_->appsrc), buffer);
    const auto push_returned = impl_->now();
    if (flow != GST_FLOW_OK) {
        return impl_->fail_terminal(ErrorCode::channel_decode_failed);
    }
    impl_->decoder_fed = true;
    impl_->session.accept_timestamp(access_unit.timestamp_ns);
    impl_->session.record_correlation(access_unit.frame, access_unit.sequence,
                                      access_unit.timestamp_ns, now - handoff_age, push_returned);
    impl_->refresh_loss_report(); // an accepted recovery IDR clears awaiting_idr
    return core::Result<void>{};
}

core::Result<void> DecodeHelper::end_of_stream() {
    if (worker_) { return worker_->end_of_stream(); }
    if (!impl_ || impl_->pipeline == nullptr) {
        return core::Result<void>{Error{ErrorCode::invalid_argument}};
    }
    if (impl_->session.terminal()) {
        return core::Result<void>{Error{impl_->session.terminal_error.value()}};
    }
    if (impl_->eos_sent) {
        return core::Result<void>{Error{ErrorCode::invalid_argument}};
    }
    if (auto failed = impl_->bus_error(); !failed.has_value()) {
        return failed;
    }
    if (gst_app_src_end_of_stream(GST_APP_SRC(impl_->appsrc)) != GST_FLOW_OK) {
        return impl_->fail_terminal(ErrorCode::channel_decode_failed);
    }
    impl_->eos_sent = true;
    return core::Result<void>{};
}

core::Result<std::size_t> DecodeHelper::pump(core::Milliseconds wait) {
    if (worker_) { return worker_->pump(wait); }
    return pump_local(wait, std::numeric_limits<std::size_t>::max());
}

DecodeReport DecodeHelper::take_backend_report() noexcept { return std::move(impl_->report); }

bool DecodeHelper::backend_drained() const noexcept { return impl_->eos_drained; }

void DecodeHelper::move_worker_frames_to(std::function<void(DecodedFrame&&)> sink) {
    impl_->on_worker_frame = std::move(sink);
}

core::Result<std::size_t> DecodeHelper::pump_local(core::Milliseconds wait, std::size_t max_frames) {
    if (!impl_ || impl_->pipeline == nullptr) {
        return core::Result<std::size_t>{Error{ErrorCode::invalid_argument}};
    }
    if (impl_->session.terminal()) {
        return core::Result<std::size_t>{Error{impl_->session.terminal_error.value()}};
    }
    std::size_t delivered = 0;
    const std::uint64_t first_timeout =
        static_cast<std::uint64_t>(std::max<std::int64_t>(wait.count, 0)) * 1'000'000ULL;
    bool first_pull = true;

    while (delivered < max_frames) {
        if (auto failed = impl_->bus_error(); !failed.has_value()) {
            return core::Result<std::size_t>{failed.error()};
        }
        // Retention-bound evaluation during the pump: stale correlations are
        // invalidated (and the session armed for an IDR resync) even when this
        // iteration ends up pulling nothing.
        if (auto status = impl_->check_pump(impl_->now()); !status) {
            return core::Result<std::size_t>{status.error()};
        }
        const std::uint64_t timeout = first_pull ? first_timeout : 0ULL;
        first_pull = false;
        GstSample* sample = gst_app_sink_try_pull_sample(GST_APP_SINK(impl_->appsink), timeout);
        const auto pull_returned = impl_->now();
        // The output in hand keeps its correlation when its OWN AU is still
        // inside retention at pull return, even if an older AU expires the
        // rest of the set in the check below (#76: deliver what is safe).
        std::optional<DecodeSessionState::PendingCorrelation> in_hand{};
        if (sample != nullptr) {
            if (GstBuffer* pulled = gst_sample_get_buffer(sample);
                pulled != nullptr && GST_BUFFER_PTS_IS_VALID(pulled)) {
                in_hand = impl_->session.take_in_window_correlation(
                    static_cast<std::uint64_t>(GST_BUFFER_PTS(pulled)), pull_returned);
            }
        }
        // A blocking pull can cross retention even when it returns no sample.
        // A late sample (past its own window) is released before surfacing the
        // recoverable loss notice; an in-window one is delivered first.
        std::optional<Error> loss_notice{};
        if (auto status = impl_->check_pump(pull_returned); !status) {
            // A decoder error that arrived during the blocking pull is
            // terminal and outranks the recoverable loss notice; the loss
            // stays visible in the cumulative counters.
            if (auto failed = impl_->bus_error(); !failed.has_value()) {
                if (sample != nullptr) {
                    ++impl_->report.frames_unmatched;
                    gst_sample_unref(sample);
                }
                return core::Result<std::size_t>{failed.error()};
            }
            if (!in_hand.has_value()) {
                if (sample != nullptr) {
                    ++impl_->report.frames_unmatched;
                    gst_sample_unref(sample);
                }
                return core::Result<std::size_t>{status.error()};
            }
            loss_notice = status.error();
        }
        if (sample == nullptr) {
            // The pull may have raced the error message; re-check before returning.
            if (auto failed = impl_->bus_error(); !failed.has_value()) {
                return core::Result<std::size_t>{failed.error()};
            }
            if (gst_app_sink_is_eos(GST_APP_SINK(impl_->appsink))) {
                // Intentional: accepted AUs stranded by a clean EOS are lost
                // and must fail this pump once rather than look successful.
                // Entries already expired were counted as expiry above.
                impl_->eos_drained = impl_->eos_sent;
                impl_->session.finish_correlations();
                if (auto status = impl_->check_pump(pull_returned); !status) {
                    return core::Result<std::size_t>{status.error()};
                }
            }
            break;
        }
        GstCaps* caps = gst_sample_get_caps(sample);
        GstBuffer* buffer = gst_sample_get_buffer(sample);
        GstVideoInfo info;
        GstVideoFrame video_frame;
        const auto map_copy_started = impl_->now();
        const bool mapped = caps != nullptr && buffer != nullptr
            && gst_video_info_from_caps(&info, caps)
            && GST_VIDEO_INFO_FORMAT(&info) == GST_VIDEO_FORMAT_I420
            && gst_video_frame_map(&video_frame, &info, buffer, GST_MAP_READ);
        if (!mapped) {
            gst_sample_unref(sample);
            impl_->session.latch_terminal(ErrorCode::channel_decode_failed);
            return core::Result<std::size_t>{Error{ErrorCode::channel_decode_failed}};
        }

        auto width = static_cast<std::uint32_t>(info.width);
        auto height = static_cast<std::uint32_t>(info.height);
        if (const auto* crop = impl_->gpu_upload ? gst_buffer_get_video_crop_meta(buffer) : nullptr) {
            if (crop->x || crop->y || crop->width > width || crop->height > height) {
                auto detail = "decoder GstVideoCropMeta: x=" + std::to_string(crop->x) +
                    ", y=" + std::to_string(crop->y) + ", width=" + std::to_string(crop->width) +
                    ", height=" + std::to_string(crop->height) + ", frame=" +
                    std::to_string(width) + "x" + std::to_string(height);
                gst_video_frame_unmap(&video_frame);
                gst_sample_unref(sample);
                return impl_->fail_terminal(ErrorCode::crop_unsupported, std::move(detail));
            }
            width = crop->width;
            height = crop->height;
        }
        if (width != impl_->caps.width || height != impl_->caps.height) {
            // No silent fallback to wrong dimensions: negotiated caps were not
            // honored by the stream, fail typed - and terminal, per the
            // post-open contract (the latch preserves channel_caps_unsupported
            // rather than converting it to channel_decode_failed).
            gst_video_frame_unmap(&video_frame);
            gst_sample_unref(sample);
            impl_->session.latch_terminal(ErrorCode::channel_caps_unsupported);
            return core::Result<std::size_t>{Error{ErrorCode::channel_caps_unsupported}};
        }

        if (impl_->report.negotiated_caps.empty()) {
            gchar* caps_text = gst_caps_to_string(caps);
            if (caps_text != nullptr) {
                impl_->report.negotiated_caps = caps_text;
                g_free(caps_text);
            }
        }

        std::shared_ptr<UploadFrame> upload;
        if (impl_->gpu_upload) {
            std::lock_guard lock(impl_->upload_caps_mutex);
            const auto status = impl_->upload_caps_status();
            if (!status || !impl_->resolved_colour) {
                gst_video_frame_unmap(&video_frame);
                gst_sample_unref(sample);
                if (!status) { return status.error(); }
                return impl_->fail_terminal(ErrorCode::codec_unsupported,
                    "decoder output: no colour metadata for decoded sample");
            }
            const auto& colour = *impl_->resolved_colour;
            upload = std::make_shared<UploadFrame>();
            switch (colour.colour.matrix) {
            case GST_VIDEO_COLOR_MATRIX_BT601: upload->matrix = YuvMatrix::bt601; break;
            case GST_VIDEO_COLOR_MATRIX_BT709: upload->matrix = YuvMatrix::bt709; break;
            default: break;
            }
            switch (colour.colour.range) {
            case GST_VIDEO_COLOR_RANGE_16_235: upload->range = YuvRange::limited; break;
            case GST_VIDEO_COLOR_RANGE_0_255: upload->range = YuvRange::full; break;
            default: break;
            }
            upload->chroma_cosited_x = (colour.chroma & GST_VIDEO_CHROMA_SITE_H_COSITED) != 0;
            upload->chroma_cosited_y = (colour.chroma & GST_VIDEO_CHROMA_SITE_V_COSITED) != 0;
        }
        DecodedFrame frame;
        frame.width = static_cast<std::uint16_t>(width);
        frame.height = static_cast<std::uint16_t>(height);
        frame.fps = impl_->caps.fps;
        const std::size_t plane_width = width;
        const std::size_t plane_height = height;
        const std::size_t chroma_width = plane_width / 2;
        const std::size_t chroma_height = plane_height / 2;
        if (!upload) {
            frame.i420.resize(plane_width * plane_height + 2 * (chroma_width * chroma_height));
        }

        const std::size_t planes[3] = {plane_width * plane_height,
                                       chroma_width * chroma_height,
                                       chroma_width * chroma_height};
        const std::size_t rows[3] = {plane_height, chroma_height, chroma_height};
        const std::size_t cols[3] = {plane_width, chroma_width, chroma_width};
        if (upload) {
            std::size_t capacity = 0;
            for (std::uint32_t plane = 0; plane < 3; ++plane) {
                const auto stride = static_cast<std::int64_t>(GST_VIDEO_FRAME_PLANE_STRIDE(&video_frame, plane));
                const auto pitch = static_cast<std::size_t>(std::max(stride, -stride));
                if (pitch < cols[plane] || pitch > 4 * plane_width) {
                    gst_video_frame_unmap(&video_frame);
                    gst_sample_unref(sample);
                    impl_->session.latch_terminal(ErrorCode::channel_decode_failed);
                    return Error{ErrorCode::channel_decode_failed};
                }
                capacity += rows[plane] * pitch;
            }
            upload->bytes.reserve(capacity);
        }
        std::size_t offset = 0;
        for (std::uint32_t plane = 0; plane < 3; ++plane) {
            const auto* source = static_cast<const std::uint8_t*>(
                GST_VIDEO_FRAME_PLANE_DATA(&video_frame, plane));
            const auto stride = GST_VIDEO_FRAME_PLANE_STRIDE(&video_frame, plane);
            const auto pitch = upload ? static_cast<std::size_t>(
                std::max<std::int64_t>(stride, -static_cast<std::int64_t>(stride))) : cols[plane];
            auto& bytes = upload ? upload->bytes : frame.i420;
            if (upload) {
                upload->planes[plane] = {offset, pitch};
                bytes.resize(offset + rows[plane] * pitch);
                upload->cpu_copies += rows[plane];
                upload->cpu_copied_bytes += planes[plane];
            }
            for (std::size_t row = 0; row < rows[plane]; ++row) {
                std::memcpy(bytes.data() + offset + row * pitch,
                            source + static_cast<std::ptrdiff_t>(row)
                                        * static_cast<std::ptrdiff_t>(stride),
                            cols[plane]);
            }
            offset += rows[plane] * pitch;
        }
        gst_video_frame_unmap(&video_frame);

        const std::uint64_t pts = static_cast<std::uint64_t>(GST_BUFFER_PTS(buffer));
        // Late pre-recovery outputs find no mapping: counted unmatched,
        // released, and never handed to the callback (frames keep their real
        // metadata; nothing is relabeled).
        const auto completed = impl_->now();
        const auto meta = in_hand.has_value() ? in_hand : impl_->session.take_correlation(pts);
        const auto arrival = impl_->arrivals.take(pts, meta ? meta->submitted_at : pull_returned,
                                                pull_returned);
        if (!meta.has_value()) {
            ++impl_->report.frames_unmatched;
        } else {
            frame.frame = meta->frame;
            frame.sequence = meta->sequence;
            frame.timestamp_ns = meta->timestamp_ns;
            if (upload) {
                upload->stream_id = impl_->session_ns;
                upload->submitted_ns = meta->push_returned_at
                    ? steady_ns(*meta->push_returned_at) : steady_ns(meta->submitted_at);
                upload->decoded_ns = steady_ns(pull_returned);
                frame.upload = std::move(upload);
            }
            if (impl_->on_completion && completed - meta->submitted_at <
                    DecodeSessionState::kCorrelationRetention) {
                DecodeCompletion event{impl_->session_ns, meta->frame,
                    meta->sequence, meta->timestamp_ns,
                    static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        meta->submitted_at.time_since_epoch()).count()),
                    static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        completed.time_since_epoch()).count())};
                if (meta->push_returned_at) {
                    event.push_returned_ns = steady_ns(*meta->push_returned_at);
                }
                if (arrival) {
                    event.sink_pad_observed_arrival_ns = steady_ns(*arrival);
                }
                event.pull_returned_ns = steady_ns(pull_returned);
                event.map_copy_started_ns = steady_ns(map_copy_started);
                event.execution = impl_->report.execution;
                if (frame.upload) {
                    event.submitted_ns = frame.upload->submitted_ns;
                    event.completed_ns = frame.upload->decoded_ns;
                    event.cpu_copies = frame.upload->cpu_copies;
                    event.cpu_copied_bytes = frame.upload->cpu_copied_bytes;
                }
                impl_->on_completion(event);
            }
            if (impl_->on_worker_frame) {
                impl_->on_worker_frame(std::move(frame));
            } else if (impl_->on_frame) {
                impl_->on_frame(frame);
            }
            ++impl_->report.frames_delivered;
            ++delivered;
        }
        gst_sample_unref(sample);
        if (loss_notice.has_value()) {
            // The in-window output was delivered; the rest of the set is lost.
            return core::Result<std::size_t>{*loss_notice};
        }
    }

    return core::Result<std::size_t>{delivered};
}

void DecodeHelper::close() noexcept {
    if (worker_) { worker_->close(); }
    if (impl_) {
        if (impl_->pipeline != nullptr && !impl_->session.terminal()) {
            impl_->session.close_correlations();
            impl_->refresh_loss_report();
        }
        impl_->release();
    }
}

bool DecodeHelper::closed() const noexcept {
    if (worker_) { return worker_->closed(); }
    return !impl_ || impl_->pipeline == nullptr;
}

const DecodeReport& DecodeHelper::report() const noexcept {
    if (worker_) { return worker_->report(); }
    static const DecodeReport empty{};
    if (!impl_) {
        return empty;
    }
    impl_->refresh_loss_report();
    return impl_->report;
}

} // namespace aa::consumer
