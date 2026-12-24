// SPDX-License-Identifier: GPL-3.0-or-later
#include "ZeroCopyDisplay.hpp"

#include "EglKnownFrameChecker.hpp"

#include <aa/consumer/gpu/DecoderPrewarm.hpp>
#include <aa/consumer/gpu/PlatformProbe.hpp>
#include <aa/consumer/gpu/QualificationAllowlist.hpp>
#include <aa/consumer/gpu/ZeroCopyPicture.hpp>

#include <string>
#include <string_view>
#include <utility>

namespace aa::display::zero_copy {

namespace {

namespace gpu = consumer::gpu;

SetupFailure refused(ErrorCode code, const consumer::Refusal& refusal, const std::string& detail = {}) {
    std::string message = "gpu_zero_copy: " + consumer::describe(refusal);
    if (!detail.empty()) {
        message += "; " + detail;
    }
    return SetupFailure{code, std::move(message)};
}

ErrorCode code_of(const consumer::Refusal& refusal) {
    using consumer::GpuRefusal;
    switch (refusal.code) {
    case GpuRefusal::runtime_missing: return ErrorCode::channel_decode_unavailable;
    case GpuRefusal::codec_unsupported: return ErrorCode::codec_unsupported;
    case GpuRefusal::restart_required: return ErrorCode::restart_required;
    default: return ErrorCode::channel_unsupported_capability;
    }
}

// §11: the identity every point of a picture carries.
std::string identity_fields(std::uint64_t frame, std::uint64_t sequence, std::uint64_t stream_id,
                            std::uint64_t capture_generation, std::uint64_t timestamp_ns) {
    return "\"frame\":" + std::to_string(frame) + ",\"sequence\":" + std::to_string(sequence)
        + ",\"stream_id\":" + std::to_string(stream_id)
        + ",\"capture_generation\":" + std::to_string(capture_generation)
        + ",\"scheduled_ns\":" + std::to_string(timestamp_ns);
}

class Session final : public DecodeSession {
public:
    Session(std::unique_ptr<gpu::ZeroCopySession> session, protocol::VideoProfile caps)
        : session_(std::move(session)), caps_(caps) {
        refresh();
    }
    core::Result<void> submit(const ipc::VideoAccessUnit& unit) override {
        auto result = session_->submit(unit);
        refresh();
        return result;
    }
    core::Result<void> end_of_stream() override { return session_->end_of_stream(); }
    core::Result<std::size_t> pump(core::Milliseconds wait) override {
        auto result = session_->pump(wait);
        refresh();
        return result;
    }
    const consumer::DecodeReport& report() const noexcept override { return report_; }
    void close() noexcept override {
        session_->close();
        try {
            refresh();
        } catch (...) {
            // Teardown never throws.
        }
    }

private:
    void refresh() {
        const gpu::ZeroCopyReport source = session_->report();
        report_.requested = consumer::DecodeBackend::nvidia;
        report_.selected_element = "v4l2-nvdec";
        report_.nvidia_enabled = true;
        report_.nvidia_cause = "route A zero copy (libv4l2 stateful decoder)";
        report_.codec = caps_.codec;
        report_.execution = consumer::DecodeExecution::worker;
        report_.frames_delivered = source.pictures_delivered;
        report_.frames_lost_retention = source.lost_retention;
        // Faults, stream changes and units naming unknown parameter sets (#316)
        // lose accepted AUs the way capacity does.
        report_.frames_lost_capacity = source.lost_fault + source.lost_stream_change + source.lost_unknown_parameter_set;
        report_.frames_lost_eos = source.lost_eos;
        report_.frames_lost_close = source.lost_close;
        report_.frames_discarded_awaiting_idr = source.discarded_awaiting_idr;
        report_.awaiting_idr = source.awaiting_idr;
        report_.worker_fault = source.worker_fault;
        report_.deferred_open = true;
    }

    const std::unique_ptr<gpu::ZeroCopySession> session_;
    const protocol::VideoProfile caps_;
    consumer::DecodeReport report_;
};

} // namespace

std::variant<Setup, SetupFailure> prepare(const std::optional<std::string>& qualification_allowlist,
                                          std::span<const protocol::VideoProfile> profiles,
                                          bool enable_prewarm) {
    using consumer::GpuRefusal;
    using consumer::Refusal;
    if (!consumer::gpu_v4l2_backend_built()) {
        return refused(ErrorCode::channel_unsupported_capability, Refusal{GpuRefusal::not_built, "AA_ENABLE_GPU_V4L2"});
    }
    Setup setup;
    auto library = gpu::make_libv4l2_device();
    if (!library.device) {
        return refused(ErrorCode::channel_decode_unavailable, *library.refusal);
    }
    setup.runtime.device = library.device;
    setup.library = library.library;
    std::string error;
    auto checker = gpu_import::EglKnownFrameChecker::create(error);
    if (!checker) {
        return refused(ErrorCode::channel_decode_unavailable, Refusal{GpuRefusal::runtime_missing, "egl"}, error);
    }
    gpu::FingerprintSources sources;
    sources.egl_vendor = checker->facts().vendor;
    sources.egl_version = checker->facts().version;
    sources.decoder_library = library.library;
    sources.decoder_library_address = library.library_address;
    const auto fingerprint = gpu::collect_platform_fingerprint(sources);
    if (!fingerprint.fingerprint) {
        return refused(ErrorCode::channel_decode_unavailable, *fingerprint.refusal);
    }
    setup.runtime.checker = std::move(checker);
    setup.runtime.platform = *fingerprint.fingerprint;
    setup.fingerprint = fingerprint.fingerprint->canonical();
    if (qualification_allowlist) {
        auto loaded = gpu::load_qualification_allowlist(*qualification_allowlist);
        if (!loaded.error.empty()) {
            return SetupFailure{ErrorCode::config_invalid, "gpu_zero_copy: qualification allowlist: " + loaded.error};
        }
        setup.runtime.allowlist = std::make_shared<gpu::LayoutAllowlist>(std::move(loaded.entries));
        setup.runtime.admission = gpu::OpenAdmission::qualification_harness;
        setup.qualification = true;
    }
    for (const protocol::VideoProfile& profile : profiles) {
        if (const auto refusal = gpu::check_zero_copy(setup.runtime, profile)) {
            return refused(code_of(*refusal), *refusal,
                           std::to_string(profile.width) + "x" + std::to_string(profile.height) + " "
                               + std::string{protocol::codec_name(profile.codec)} + "; platform fingerprint "
                               + setup.fingerprint);
        }
    }
    if (enable_prewarm) {
        setup.runtime.prewarm = std::make_shared<gpu::DecoderPrewarm>(setup.runtime.device, setup.runtime.device_path);
    }
    return setup;
}

DecodeSessionFactory decode_sessions(gpu::ZeroCopyRuntime runtime, SessionHooks hooks, gpu::ZeroCopyTiming timing) {
    return [runtime = std::move(runtime), hooks = std::move(hooks), timing](
               const consumer::DecodeConfig& config) -> core::Result<std::unique_ptr<DecodeSession>> {
        gpu::ZeroCopyConfig session;
        session.caps = config.caps;
        session.timing = timing;
        session.on_event = hooks.on_event;
        session.on_detach = hooks.on_detach;
        // §16 gate 7: decode completion and mailbox drops at the decoder
        // boundary, so a superseded picture keeps its record.
        if (config.on_completion) {
            session.on_decoded = [on_completion = config.on_completion](const gpu::ZeroCopyPicture& picture) {
                consumer::DecodeCompletion completion;
                completion.session_ns = picture.stream_id;
                completion.capture_generation = picture.capture_generation;
                completion.frame = picture.frame;
                completion.sequence = picture.sequence;
                completion.timestamp_ns = picture.timestamp_ns;
                completion.submitted_ns = picture.submitted_ns;
                completion.completed_ns = picture.decoded_ns;
                completion.execution = consumer::DecodeExecution::worker;
                completion.cpu_copies = 0;
                completion.cpu_copied_bytes = 0;
                on_completion(completion);
            };
        }
        if (hooks.on_event) {
            session.on_dropped = [emit = hooks.on_event](const gpu::ZeroCopyPicture& picture,
                                                         std::string_view disposition, std::string_view cause) {
                emit("{\"event\":\"video_zero_copy_disposition\"," + identity_fields(picture.frame, picture.sequence,
                         picture.stream_id, picture.capture_generation, picture.timestamp_ns)
                     + ",\"submitted_ns\":" + std::to_string(picture.submitted_ns)
                     + ",\"decoded_ns\":" + std::to_string(picture.decoded_ns) + ",\"disposition\":\""
                     + std::string{disposition} + "\",\"cause\":\"" + std::string{cause} + "\"}");
            };
            session.on_fence_seen = [emit = hooks.on_event](const gpu::FrameIdentity& frame, std::uint64_t observed_ns) {
                emit("{\"event\":\"video_fence_seen\"," + identity_fields(frame.frame, frame.sequence, frame.stream_id,
                         frame.capture_generation, frame.timestamp_ns)
                     + ",\"fence_seen_ns\":" + std::to_string(observed_ns) + "}");
            };
        }
        session.on_picture = [on_frame = config.on_frame](const gpu::ZeroCopyPicture& picture) {
            if (on_frame) {
                consumer::DecodedFrame frame;
                frame.frame = picture.frame;
                frame.sequence = picture.sequence;
                frame.timestamp_ns = picture.timestamp_ns;
                frame.width = picture.width;
                frame.height = picture.height;
                frame.fps = picture.fps;
                frame.gpu = std::make_shared<const gpu::ZeroCopyPicture>(picture);
                on_frame(frame);
            }
        };
        consumer::Refusal refusal;
        auto opened = gpu::ZeroCopySession::open(runtime, std::move(session), &refusal);
        if (!opened.has_value()) {
            if (hooks.on_event) {
                hooks.on_event("{\"event\":\"gpu_refused\",\"cause\":\"" + consumer::describe(refusal) + "\"}");
            }
            return opened.error();
        }
        return std::unique_ptr<DecodeSession>(std::make_unique<Session>(std::move(opened.value()), config.caps));
    };
}

} // namespace aa::display::zero_copy
