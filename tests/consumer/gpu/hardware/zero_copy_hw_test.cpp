// SPDX-License-Identifier: GPL-3.0-or-later
// Jetson hardware tests of route A (#85 PR 4b, docs/gpu-video.md §8, §16):
// the real decoder through libv4l2, the built-in known IDRs, the real EGL
// import, and pixels against a software decode. Every case skips unless
// AA_GPU_HW_TESTS=1; run on the Jetson in the desktop session (DISPLAY) with
// nothing else using the decoder. Clips are encoded and reference-decoded with
// GStreamer software elements into TMPDIR.
//
// The allowlist entries are the #85 layout evidence (probe run probefix-9),
// PROVISIONAL and opened with OpenAdmission::qualification_harness. Nothing
// here approves them. AA_GPU_HW_ALLOWLIST_OUT=PATH writes them, with this
// platform's fingerprint, as a qualification allowlist file.
#include "EglKnownFrameChecker.hpp"
#include "StatefulDecoder.hpp"

#include <aa/consumer/gpu/Bitstream.hpp>
#include <aa/consumer/gpu/DecoderPrewarm.hpp>
#include <aa/consumer/gpu/PlatformProbe.hpp>
#include <aa/consumer/gpu/QualificationAllowlist.hpp>
#include <aa/consumer/gpu/ZeroCopySession.hpp>
#ifdef AA_GPU_HW_NVDEC_CPU
#include <aa/consumer/Decode.hpp>
#endif

#include "HardwareClips.hpp"
#include "probe_core.hpp"

#include <linux/v4l2-controls.h>

#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>

namespace aa::consumer::gpu {
namespace {

using namespace std::chrono_literals;
using display::gpu_import::EglKnownFrameChecker;
using protocol::VideoCodec;
using hardware::Clip;
using hardware::clip;
using hardware::clip_from_file;

constexpr const char* kEvidenceMultimedia = "39.2.2-20261112230500";
constexpr std::uint64_t kModifier = 0x0300000000606014ULL;
constexpr const char* kEvidence = "#85 layout evidence, probe run probefix-9 (2026-12-02), provisional";
constexpr auto kArmSchedulingMargin = 1s;

struct Platform {
    std::shared_ptr<V4l2Device> device;
    std::shared_ptr<EglKnownFrameChecker> checker;
    PlatformFingerprint fingerprint;
    std::string libv4l2;
    std::string skip;
};

const Platform& platform() {
    static const Platform result = [] {
        Platform value;
        const char* enabled = std::getenv("AA_GPU_HW_TESTS");
        if (enabled == nullptr || std::string_view{enabled} != "1") {
            value.skip = "set AA_GPU_HW_TESTS=1 on the Jetson";
            return value;
        }
        if (access(kDecoderDevice, R_OK | W_OK) != 0) {
            value.skip = std::string{"no "} + kDecoderDevice;
            return value;
        }
        auto library = make_libv4l2_device();
        std::string error;
        value.checker = EglKnownFrameChecker::create(error);
        if (!library.device || !value.checker) {
            value.skip = "runtime: " + (library.refusal ? describe(*library.refusal) : error);
            return value;
        }
        value.device = library.device;
        value.libv4l2 = library.library;
        FingerprintSources sources;
        sources.egl_vendor = value.checker->facts().vendor;
        sources.egl_version = value.checker->facts().version;
        sources.decoder_library = value.libv4l2;
        sources.decoder_library_address = library.library_address;
        const auto collected = collect_platform_fingerprint(sources);
        if (!collected.fingerprint) {
            value.skip = describe(*collected.refusal);
            return value;
        }
        value.fingerprint = *collected.fingerprint;
        if (value.fingerprint.package_version(kMultimediaPackage) != kEvidenceMultimedia) {
            value.skip = "the layout evidence is for another multimedia package";
            return value;
        }
        std::cout << "[hw] libv4l2: " << value.libv4l2 << "\n[hw] fingerprint: " << value.fingerprint.canonical()
                  << std::endl;
        return value;
    }();
    return result;
}

#define AA_HW_OR_SKIP()                                    \
    if (!platform().skip.empty()) {                        \
        GTEST_SKIP() << platform().skip;                   \
    }

// One entry per proposed class (#85 evidence comment), provisional.
std::vector<LayoutEntry> evidence_entries(std::uint64_t modifier = kModifier) {
    std::vector<LayoutEntry> entries;
    for (const auto codec : {VideoCodec::h264, VideoCodec::h265}) {
        for (const auto& [width, height] : {std::pair{800U, 480U}, {1280U, 720U}, {1920U, 1088U}, {2560U, 1440U}}) {
            LayoutEntry entry;
            entry.l4t_release = platform().fingerprint.l4t_release;
            entry.multimedia_version = kEvidenceMultimedia;
            entry.codec = codec;
            entry.min_coded_width = entry.max_coded_width = width;
            entry.min_coded_height = entry.max_coded_height = height;
            entry.fingerprint = platform().fingerprint.canonical();
            entry.modifier = modifier;
            entry.plane_count = 2;
            entry.distinct_fds = 1;
            entry.pitch_alignment = width == 800 ? 32 : 64;
            if (width == 800) {
                entry.fixed_plane1_offset = 442368;
                entry.fixed_allocation_size = 679936;
            } else {
                entry.plane1_row_alignment = 128;
                entry.chroma_row_alignment = 128;
                entry.allocation_alignment = 1;
            }
            entry.allocation_size_exact = true;
            entry.progress_reserve = codec == VideoCodec::h264 ? 5 : 7; // measured MIN_BUFFERS_FOR_CAPTURE
            entry.status = EntryStatus::provisional;
            entry.evidence = kEvidence;
            entries.push_back(entry);
        }
    }
    return entries;
}

struct Pixels {
    double whole{1e9};
    double edge{1e9};
    double flipped{-1.0};
    unsigned compared{};
};

// A presenter on the test thread: samples each delivered frame through the
// real import path and retires it with a ContextFinished proof.
struct Presenter {
    std::shared_ptr<GpuPathState> state = std::make_shared<GpuPathState>();
    std::unique_ptr<ZeroCopySession> session;
    std::mutex mutex;
    std::vector<ZeroCopyPicture> delivered;
    std::vector<std::string> events;
    std::vector<ErrorCode> errors;
    Pixels pixels;
    std::uint64_t next_frame{1};
    std::chrono::milliseconds first_arm_budget{};

    ~Presenter() {
        {
            const std::lock_guard lock{mutex};
            delivered.clear();
        }
        session.reset();
        EXPECT_EQ(state->join_retired(5s), 0U);
        platform().checker->release_thread();
    }

    ZeroCopyRuntime runtime(std::uint64_t modifier = kModifier) {
        ZeroCopyRuntime runtime;
        runtime.device = platform().device;
        runtime.checker = platform().checker;
        runtime.platform = platform().fingerprint;
        runtime.allowlist = std::make_shared<LayoutAllowlist>(evidence_entries(modifier));
        runtime.admission = OpenAdmission::qualification_harness;
        runtime.state = state;
        runtime.prewarm = std::make_shared<DecoderPrewarm>(runtime.device, runtime.device_path);
        return runtime;
    }
    ZeroCopyConfig config(VideoCodec codec, unsigned width, unsigned height) {
        ZeroCopyConfig config;
        config.caps = protocol::VideoProfile{static_cast<std::uint16_t>(width), static_cast<std::uint16_t>(height), 30,
                                             codec};
        config.on_picture = [this](const ZeroCopyPicture& picture) {
            const std::lock_guard lock{mutex};
            delivered.push_back(picture);
        };
        config.on_event = [this](std::string line) {
            const std::lock_guard lock{mutex};
            events.push_back(std::move(line));
        };
        return config;
    }
    bool open(const ZeroCopyRuntime& value, ZeroCopyConfig configuration) {
        first_arm_budget = kDecoderPrewarmWait + configuration.timing.open_deadline + kArmSchedulingMargin;
        Refusal refused;
        auto opened = ZeroCopySession::open(value, std::move(configuration), &refused);
        if (!opened.has_value()) {
            ADD_FAILURE() << describe(refused);
            return false;
        }
        session = std::move(opened.value());
        return true;
    }
    bool submit(const std::vector<std::uint8_t>& data) {
        ipc::VideoAccessUnit unit;
        unit.frame = next_frame;
        unit.sequence = next_frame;
        unit.timestamp_ns = next_frame * 33'000'000;
        unit.payload = data;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        for (;;) {
            const auto result = session->submit(unit);
            if (result.has_value()) {
                ++next_frame;
                return true;
            }
            if (result.error().code() != ErrorCode::ipc_queue_full || std::chrono::steady_clock::now() > deadline) {
                errors.push_back(result.error().code());
                return false;
            }
            static_cast<void>(session->pump(core::Milliseconds{2}));
        }
    }
    template<class Done>
    bool pump_until(Done done, std::chrono::milliseconds budget = 5s) {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto pumped = session->pump(core::Milliseconds{2});
            if (!pumped.has_value()) {
                errors.push_back(pumped.error().code());
                if (pumped.error().code() != ErrorCode::ipc_consumer_rejected) {
                    return done();
                }
            }
            if (done()) {
                return true;
            }
        }
        return false;
    }
    // Later AUs would reach the decoder in a burst if queued before arming.
    bool submit_first_and_wait_for_arm(const std::vector<std::uint8_t>& data) {
        return submit(data) && pump_until([&] { return session->report().opens != 0; }, first_arm_budget);
    }
    // Samples and retires every delivered picture against `references`,
    // indexed by AU id - `first`.
    std::vector<std::uint64_t> consume(const std::vector<std::vector<std::uint8_t>>& references,
                                       std::uint64_t first = 1) {
        std::vector<ZeroCopyPicture> taken;
        {
            const std::lock_guard lock{mutex};
            taken.swap(delivered);
        }
        std::vector<std::uint64_t> frames;
        for (auto& picture : taken) {
            auto lease = picture.slot->take();
            if (!lease) {
                ADD_FAILURE() << "lease already taken";
                continue;
            }
            std::string error;
            auto& checker = *platform().checker;
            lease->mark_submitted(checker.context_id(error));
            std::vector<std::uint8_t> rgba;
            const bool sampled = checker.sample(lease->frame(), Rect{0, 0, picture.width, picture.height}, rgba, error);
            lease->report_import(sampled);
            EXPECT_TRUE(sampled) << error;
            if (sampled && picture.frame >= first && picture.frame - first < references.size()) {
                const unsigned w = picture.width;
                const unsigned h = picture.height;
                const auto expected = gpu_probe::i420_to_rgba(references[picture.frame - first].data(), w, h,
                                                              gpu_probe::Matrix::bt709);
                pixels.whole = std::min(pixels.whole, gpu_probe::psnr_rgba(rgba, expected, w, h, 0, 0, w, h));
                pixels.edge = std::min({pixels.edge, gpu_probe::psnr_rgba(rgba, expected, w, h, 0, h - 8, w, h),
                                        gpu_probe::psnr_rgba(rgba, expected, w, h, w - 8, 0, w, h)});
                pixels.flipped = std::max(pixels.flipped,
                                          gpu_probe::psnr_rgba(rgba, expected, w, h, 0, 0, w, h, true));
                ++pixels.compared;
            }
            const auto proof = lease->finished(checker.finish());
            if (proof) {
                std::move(*lease).retire(*proof);
            } else {
                ADD_FAILURE() << "no ContextFinished proof";
            }
            frames.push_back(picture.frame);
        }
        return frames;
    }
    // Feeds AU after AU, letting each pass bring out a picture before the next.
    // With complete frames (§8 "Decoder input mode") each AU's own picture
    // comes out; a decoder that refused the controls holds one or two until
    // later AUs or the drain.
    bool decode_all(const std::vector<std::vector<std::uint8_t>>& units,
                    const std::vector<std::vector<std::uint8_t>>& references, std::uint64_t first = 1) {
        std::uint64_t last_seen = first - 1;
        const auto take = [&] {
            for (const auto frame : consume(references, first)) {
                last_seen = std::max(last_seen, frame);
            }
        };
        for (std::size_t i = 0; i < units.size(); ++i) {
            const bool submitted = i == 0 ? submit_first_and_wait_for_arm(units[i]) : submit(units[i]);
            if (!submitted) {
                return false;
            }
            // Arming can finish before the first picture reaches the mailbox.
            // Give that picture the same pickup window as every later input.
            const std::uint64_t before = last_seen;
            static_cast<void>(pump_until([&] {
                take();
                return last_seen > before;
            }, 100ms));
        }
        if (!session->end_of_stream().has_value()) {
            return false;
        }
        return pump_until([&] {
            take();
            return session->drained() && last_seen == first + units.size() - 1;
        });
    }
    std::string event(const std::string& name) {
        const std::lock_guard lock{mutex};
        for (auto it = events.rbegin(); it != events.rend(); ++it) {
            if (it->find("\"event\":\"" + name + "\"") != std::string::npos) {
                return *it;
            }
        }
        return {};
    }
    static long field(const std::string& line, const std::string& key) {
        const auto at = line.find("\"" + key + "\":");
        return at == std::string::npos ? -1 : std::strtol(line.c_str() + at + key.size() + 3, nullptr, 10);
    }
    void print_events() {
        const std::lock_guard lock{mutex};
        for (const auto& line : events) {
            std::cout << "[hw] " << line << '\n';
        }
    }
};

struct Class {
    VideoCodec codec;
    unsigned width;
    unsigned height;
};

std::string class_name(const testing::TestParamInfo<Class>& info) {
    return std::string{info.param.codec == VideoCodec::h264 ? "h264" : "h265"} + "_"
        + std::to_string(info.param.width) + "x" + std::to_string(info.param.height);
}

class HardwareClasses : public testing::TestWithParam<Class> {};

// §8 open with the built-in known IDR, the LAST-less drain, restart without
// REQBUFS, then every picture against the software decode (§16 gate 1).
TEST_P(HardwareClasses, OpensValidatesAndDecodesWithCorrectPixels) {
    AA_HW_OR_SKIP();
    const Class& which = GetParam();
    const auto fixture = clip(which.codec, which.width, which.height, 30);
    ASSERT_NE(fixture, nullptr) << "clip generation (gst-launch with x264/x265 and avdec)";
    Presenter run;
    ASSERT_TRUE(run.open(run.runtime(), run.config(which.codec, which.width, which.height)));
    const bool decoded = run.decode_all(fixture->units, fixture->references);
    run.print_events();
    const auto report = run.session->report();
    ASSERT_TRUE(decoded) << report.last_refusal << " published " << report.pictures_published;
    EXPECT_FALSE(report.worker_fault) << report.last_refusal;
    EXPECT_EQ(report.opens, 1U);
    EXPECT_EQ(report.pictures_published, 30U);
    EXPECT_EQ(report.lost_eos, 0U);
    EXPECT_EQ(report.pool.import_failures, 0U);
    EXPECT_EQ(report.pool.buffers_quarantined, 0U);
    EXPECT_NE(report.open_drain_basis, DrainBasis::none);
    EXPECT_LE(Presenter::field(run.event("gpu_open"), "open_ms"), 1000);
    EXPECT_EQ(run.pixels.compared, 30U);
    std::cout << "[hw] pixels: compared " << run.pixels.compared << " psnr_min " << run.pixels.whole << " edge_min "
              << run.pixels.edge << " flipped_max " << run.pixels.flipped << " open_drain "
              << drain_basis_name(report.open_drain_basis) << " end_drain " << drain_basis_name(report.end_drain_basis)
              << " granted " << report.granted_capture_buffers << " min " << report.min_capture_buffers << std::endl;
    EXPECT_GE(run.pixels.whole, 50.0);
    EXPECT_GE(run.pixels.edge, 50.0);
    EXPECT_LT(run.pixels.flipped, 50.0);
    run.session->close();
    EXPECT_FALSE(run.state->restart_required());
}

INSTANTIATE_TEST_SUITE_P(Route, HardwareClasses,
                         testing::Values(Class{VideoCodec::h264, 800, 480}, Class{VideoCodec::h264, 1280, 720},
                                         Class{VideoCodec::h264, 1920, 1080}, Class{VideoCodec::h264, 2560, 1440},
                                         Class{VideoCodec::h265, 800, 480}, Class{VideoCodec::h265, 1280, 720},
                                         Class{VideoCodec::h265, 1920, 1080}, Class{VideoCodec::h265, 2560, 1440}),
                         class_name);

// The known-frame check must refuse a wrong layout: modifier suffix 10 imports
// and fails the pixels in the #85 evidence.
TEST(Hardware, AWrongModifierIsRefusedByTheKnownFrame) {
    AA_HW_OR_SKIP();
    const auto fixture = clip(VideoCodec::h264, 1280, 720, 5);
    ASSERT_NE(fixture, nullptr);
    Presenter run;
    ASSERT_TRUE(run.open(run.runtime(0x0300000000606010ULL), run.config(VideoCodec::h264, 1280, 720)));
    ASSERT_TRUE(run.submit(fixture->units[0]));
    ASSERT_TRUE(run.pump_until([&] { return run.session->report().worker_fault.has_value(); }, run.first_arm_budget));
    run.print_events();
    EXPECT_EQ(run.session->report().last_refusal, "layout_unqualified (cause known_frame_mismatch)");
    EXPECT_EQ(run.session->report().pictures_published, 0U);
}

// §16 gate 5 in part: same-size reopens, each with the §8 validation.
TEST(Hardware, RepeatedReopensStayWithinTheOpenDeadline) {
    AA_HW_OR_SKIP();
    const auto fixture = clip(VideoCodec::h264, 1920, 1080, 30);
    ASSERT_NE(fixture, nullptr);
    const char* count_text = std::getenv("AA_GPU_HW_REOPENS");
    const int count = count_text != nullptr ? std::atoi(count_text) : 100;
    std::vector<long> opens;
    std::vector<long> drains;
    for (int i = 0; i < count; ++i) {
        Presenter run;
        ASSERT_TRUE(run.open(run.runtime(), run.config(VideoCodec::h264, 1920, 1080)));
        ASSERT_TRUE(run.submit_first_and_wait_for_arm(fixture->units[0]))
            << i << ' ' << run.session->report().last_refusal;
        ASSERT_TRUE(run.submit(fixture->units[1]));
        ASSERT_TRUE(run.pump_until([&] { return !run.consume(fixture->references).empty(); }))
            << i << ' ' << run.session->report().last_refusal;
        const auto line = run.event("gpu_open");
        ASSERT_NE(line.find("\"result\":\"armed\""), std::string::npos) << line;
        opens.push_back(Presenter::field(line, "open_ms"));
        drains.push_back(Presenter::field(line, "drain_ms"));
        EXPECT_GE(run.pixels.whole, 50.0) << i;
        EXPECT_EQ(run.pixels.compared, 1U);
        run.session->close();
        ASSERT_FALSE(run.state->restart_required()) << i;
    }
    const auto summary = [](std::vector<long> values) {
        std::sort(values.begin(), values.end());
        return "min " + std::to_string(values.front()) + " p50 " + std::to_string(values[values.size() / 2]) + " max "
            + std::to_string(values.back());
    };
    std::cout << "[hw] reopens " << count << " open_ms " << summary(opens) << " drain_ms " << summary(drains)
              << std::endl;
    EXPECT_LE(*std::max_element(opens.begin(), opens.end()), 1000);
}

// #300: the silence between drain events, with an idle bound long enough to
// see anything that follows. Evidence for kDrainIdle.
TEST(Hardware, MeasuresTheDrainGapsBehindTheIdleBound) {
    AA_HW_OR_SKIP();
    long worst = 0;
    for (const auto& which : {Class{VideoCodec::h264, 1920, 1080}, Class{VideoCodec::h265, 2560, 1440}}) {
        const auto fixture = clip(which.codec, which.width, which.height, 30);
        ASSERT_NE(fixture, nullptr);
        std::vector<long> known;
        std::vector<long> stream;
        for (int i = 0; i < 10; ++i) {
            Presenter run;
            auto config = run.config(which.codec, which.width, which.height);
            config.timing.drain_idle = 2000ms;
            config.timing.open_deadline = 6000ms;
            config.timing.drain_deadline = 6000ms;
            ASSERT_TRUE(run.open(run.runtime(), std::move(config)));
            std::vector<std::vector<std::uint8_t>> units(fixture->units.begin(), fixture->units.begin() + 10);
            ASSERT_TRUE(run.decode_all(units, fixture->references)) << run.session->report().last_refusal;
            known.push_back(Presenter::field(run.event("gpu_open"), "drain_longest_gap_us"));
            stream.push_back(Presenter::field(run.event("gpu_drain"), "longest_gap_us"));
            // A missing measurement (-1) must not pass as a short gap.
            ASSERT_GE(known.back(), 0) << run.event("gpu_open");
            ASSERT_GE(stream.back(), 0) << run.event("gpu_drain");
        }
        const long known_max = *std::max_element(known.begin(), known.end());
        const long stream_max = *std::max_element(stream.begin(), stream.end());
        worst = std::max({worst, known_max, stream_max});
        std::cout << "[hw] drain gaps " << which.width << "x" << which.height << ": known-IDR max " << known_max
                  << " us, end-of-stream max " << stream_max << " us over 10 runs" << std::endl;
    }
    // The product bound leaves at least a factor of two.
    EXPECT_LT(worst * 2, std::chrono::duration_cast<std::chrono::microseconds>(kDrainIdle).count());
}

// What makes the decoder raise SOURCE_CHANGE and output a single access unit
// (§8 steps 1-2), without the input-mode controls and with complete frames.
// Asserts the behaviour the open sequence relies on (E15): the known IDR with
// the flush buffer behind it raises SOURCE_CHANGE, decodes and ends with EOS.
// With complete frames a lone IDR (or one with a delimiter) also raises
// SOURCE_CHANGE and decodes before any flush; EOS still needs the flush.
TEST(Hardware, MeasuresWhatBringsOutASingleKnownIdr) {
    AA_HW_OR_SKIP();
    enum class Then { nothing, flush, same_again, delimiter };
    for (const auto codec : {VideoCodec::h264, VideoCodec::h265}) {
        const KnownIdr* idr = find_known_idr(codec, 8, 1280, 720);
        ASSERT_NE(idr, nullptr);
        for (const bool complete : {false, true})
        for (const auto then : {Then::nothing, Then::flush, Then::same_again, Then::delimiter}) {
            auto opened = v4l2::StatefulDecoder::open(platform().device, kDecoderDevice, codec, 4, 4U * 1024U * 1024U,
                                                      v4l2::InputMode{complete, complete});
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<v4l2::StatefulDecoder>>(opened));
            auto& decoder = *std::get<std::unique_ptr<v4l2::StatefulDecoder>>(opened);
            std::vector<std::uint8_t> unit{idr->access_unit.begin(), idr->access_unit.end()};
            if (then == Then::delimiter) {
                const std::vector<std::uint8_t> aud = codec == VideoCodec::h264
                    ? std::vector<std::uint8_t>{0, 0, 0, 1, 0x09, 0xf0}
                    : std::vector<std::uint8_t>{0, 0, 0, 1, 0x46, 0x01, 0x50};
                unit.insert(unit.end(), aud.begin(), aud.end());
            }
            ASSERT_EQ(decoder.queue_output(unit, 1), v4l2::Io::ok);
            if (then == Then::flush) {
                ASSERT_EQ(decoder.queue_output({}, 2), v4l2::Io::ok);
            }
            if (then == Then::same_again) {
                ASSERT_EQ(decoder.queue_output(unit, 3), v4l2::Io::ok);
            }
            long source_at = -1;
            long picture_at = -1;
            long eos_at = -1;
            unsigned pictures = 0;
            unsigned returned = 0;
            bool flushed = then == Then::flush;
            long flush_at = -1;
            const auto started = std::chrono::steady_clock::now();
            const auto elapsed = [&] {
                return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now() - started)
                                             .count());
            };
            while (elapsed() < 1500) {
                bool flag = false;
                while (decoder.dequeue_output(flag) == v4l2::Io::ok) {
                    ++returned;
                }
                v4l2::Event event;
                while (decoder.dequeue_event(event) == v4l2::Io::ok) {
                    if (event.source_change && !decoder.capture_streaming()) {
                        source_at = elapsed();
                        ASSERT_TRUE(std::holds_alternative<v4l2::CaptureSetup>(decoder.setup_capture(4)));
                    }
                    if (event.end_of_stream && eos_at < 0) {
                        eos_at = elapsed();
                    }
                }
                // Without an early flush, flush after 500 ms to see the picture.
                if (!flushed && decoder.capture_streaming() && elapsed() > 500) {
                    ASSERT_EQ(decoder.queue_output({}, 2), v4l2::Io::ok);
                    flushed = true;
                    flush_at = elapsed();
                }
                v4l2::Dequeued buffer;
                while (decoder.dequeue_capture(buffer) == v4l2::Io::ok) {
                    if (buffer.bytesused != 0) {
                        ++pictures;
                        if (picture_at < 0) {
                            picture_at = elapsed();
                        }
                    }
                    if (!buffer.last) {
                        ASSERT_EQ(decoder.queue_capture(buffer.index), v4l2::Io::ok);
                    }
                }
                std::this_thread::sleep_for(1ms);
            }
            const char* name = then == Then::nothing ? "alone" : then == Then::flush ? "then flush"
                : then == Then::same_again ? "twice" : "with delimiter";
            std::cout << "[hw] known " << (codec == VideoCodec::h264 ? "H.264" : "H.265")
                      << (complete ? " complete_frames" : " legacy") << " IDR " << name
                      << ": source_change_ms " << source_at << " first_picture_ms " << picture_at << " pictures "
                      << pictures << " eos_ms " << eos_at << " later_flush_ms " << flush_at << " outputs_back "
                      << returned << " queued " << decoder.outputs_queued() << std::endl;
            SCOPED_TRACE(name);
            SCOPED_TRACE(complete ? "complete frames" : "legacy");
            if (complete) {
                EXPECT_GE(source_at, 0);
                EXPECT_EQ(pictures, then == Then::same_again ? 2U : 1U);
                ASSERT_GE(picture_at, 0);
                if (then == Then::flush) {
                    EXPECT_GE(eos_at, 0);
                } else { // no flush needed for the picture
                    ASSERT_GE(flush_at, 0);
                    EXPECT_LT(picture_at, flush_at);
                }
                continue;
            }
            if (then == Then::nothing) {
                EXPECT_EQ(source_at, -1);
                EXPECT_EQ(pictures, 0U);
                continue;
            }
            EXPECT_GE(source_at, 0);
            EXPECT_GE(eos_at, 0);
            EXPECT_EQ(pictures, then == Then::same_again ? 2U : 1U);
            ASSERT_GE(picture_at, 0);
            if (then == Then::same_again) { // the second AU brings out the first
                EXPECT_LT(picture_at, flush_at);
            } else if (then == Then::delimiter) { // only a flush does
                ASSERT_GE(flush_at, 0);
                EXPECT_GE(picture_at, flush_at);
            }
        }
    }
}

// The input modes of the hold measurements (§8 "Decoder input mode").
enum class Mode { legacy, complete_frames, gated };
const char* mode_name(Mode mode) {
    return mode == Mode::legacy ? "legacy" : mode == Mode::complete_frames ? "complete_frames" : "complete_frames+gate";
}
// legacy: no control (today's fallback); complete_frames: no DPB control;
// gated: what the session asks, DISABLE_DPB only for a non-reordering,
// single-reference SPS whose built-in qualification picture passes the gate too
// (the built-in H.265 IDRs do not: those streams keep the buffer).
v4l2::InputMode input_mode(Mode mode, VideoCodec codec, std::span<const std::uint8_t> first_unit) {
    if (mode == Mode::legacy) {
        return {false, false};
    }
    const auto info = inspect_access_unit(codec, first_unit);
    const KnownIdr* known = info.sequence ? find_known_idr(codec, info.sequence->bit_depth,
                                                            info.sequence->visible.width, info.sequence->visible.height)
                                          : nullptr;
    const bool built_in_passes =
        known != nullptr && inspect_access_unit(codec, known->access_unit).dpb == DpbVerdict::skippable;
    return {true, mode == Mode::gated && info.dpb == DpbVerdict::skippable && built_in_passes};
}

// Whether a stream picture comes out before the next access unit is queued:
// AUs 100 ms apart. With complete frames (and the reorder gate) every picture
// comes out on its own AU, plain or with an access-unit delimiter in its own
// buffer after each AU. Without the controls (the fallback when a decoder
// refuses them) the measured hold of E15 stays: one AU, and the public
// display-delay controls are refused.
TEST(Hardware, MeasuresWhetherAPictureWaitsForTheNextAccessUnit) {
    AA_HW_OR_SKIP();
    for (const auto codec : {VideoCodec::h264, VideoCodec::h265}) {
        for (const char* profile : {"main", "high"}) {
            const auto fixture = clip(codec, 1280, 720, 12, std::string_view{profile} == "main" ? 'a' : 'b');
            ASSERT_NE(fixture, nullptr);
            struct Run {
                Mode mode;
                int variant; // 0 plain, 2 public display-delay controls, 3 delimiter buffer
            };
            for (const auto& [mode, variant] : {Run{Mode::gated, 0}, Run{Mode::gated, 3}, Run{Mode::complete_frames, 0},
                                                Run{Mode::legacy, 0}, Run{Mode::legacy, 2}}) {
                const auto requested = input_mode(mode, codec, fixture->units.front());
                auto opened = v4l2::StatefulDecoder::open(platform().device, kDecoderDevice, codec, 6,
                                                          4U * 1024U * 1024U, requested);
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<v4l2::StatefulDecoder>>(opened));
                auto& decoder = *std::get<std::unique_ptr<v4l2::StatefulDecoder>>(opened);
                if (requested.complete_frames) {
                    ASSERT_EQ(decoder.input_mode().complete_frames, v4l2::ControlResult::applied);
                }
                if (requested.disable_dpb) {
                    ASSERT_EQ(decoder.input_mode().disable_dpb, v4l2::ControlResult::applied);
                }
                std::string controls = "none";
                if (variant == 2) {
                    const bool enabled = decoder.set_control(V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY_ENABLE, 1)
                        == v4l2::Io::ok;
                    const bool zero = decoder.set_control(V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY, 0) == v4l2::Io::ok;
                    controls = std::string{"display_delay enable="} + (enabled ? "ok" : decoder.last_error())
                        + " zero=" + (zero ? "ok" : decoder.last_error());
                }
                std::vector<double> latencies;
                unsigned before_next = 0;
                unsigned pictures = 0;
                std::map<std::uint64_t, std::chrono::steady_clock::time_point> sent;
                const auto service = [&](std::chrono::milliseconds window, std::uint64_t current) {
                    const auto until = std::chrono::steady_clock::now() + window;
                    while (std::chrono::steady_clock::now() < until) {
                        bool flag = false;
                        while (decoder.dequeue_output(flag) == v4l2::Io::ok) {
                        }
                        v4l2::Event event;
                        while (decoder.dequeue_event(event) == v4l2::Io::ok) {
                            if (event.source_change && !decoder.capture_streaming()) {
                                ASSERT_TRUE(std::holds_alternative<v4l2::CaptureSetup>(decoder.setup_capture(4)));
                            }
                        }
                        v4l2::Dequeued buffer;
                        while (decoder.dequeue_capture(buffer) == v4l2::Io::ok) {
                            if (buffer.bytesused != 0) {
                                ++pictures;
                                before_next += buffer.timestamp == current ? 1U : 0U;
                                // AU 1 also waits for the capture setup: not counted.
                                if (buffer.timestamp != 1) {
                                    latencies.push_back(std::chrono::duration<double, std::milli>(
                                                            std::chrono::steady_clock::now() - sent[buffer.timestamp])
                                                            .count());
                                }
                            }
                            ASSERT_EQ(decoder.queue_capture(buffer.index), v4l2::Io::ok);
                        }
                        std::this_thread::sleep_for(250us);
                    }
                };
                for (std::size_t i = 0; i < fixture->units.size(); ++i) {
                    const auto& unit = fixture->units[i];
                    sent[i + 1] = std::chrono::steady_clock::now();
                    ASSERT_EQ(decoder.queue_output(unit, i + 1), v4l2::Io::ok);
                    if (variant == 3) { // a delimiter in its own buffer
                        const std::vector<std::uint8_t> delimiter = codec == VideoCodec::h264
                            ? std::vector<std::uint8_t>{0, 0, 0, 1, 0x09, 0xf0}
                            : std::vector<std::uint8_t>{0, 0, 0, 1, 0x46, 0x01, 0x50};
                        service(1ms, i + 1);
                        ASSERT_EQ(decoder.queue_output(delimiter, 1000 + i), v4l2::Io::ok);
                    }
                    service(100ms, i + 1);
                }
                std::sort(latencies.begin(), latencies.end());
                ASSERT_FALSE(latencies.empty());
                const double median = latencies[latencies.size() / 2];
                std::cout << "[hw] hold " << (codec == VideoCodec::h264 ? "H.264 " : "H.265 ") << profile << ' '
                          << mode_name(mode) << (requested.disable_dpb ? " (dpb off)" : "")
                          << (variant == 3 ? " delimiter buffer" : "") << " controls " << controls << ": pictures "
                          << pictures << "/" << fixture->units.size() << " out_before_next_au " << before_next
                          << " latency_ms median " << median << " max " << latencies.back() << std::endl;
                if (mode == Mode::legacy) {
                    EXPECT_EQ(pictures, fixture->units.size() - 1); // the last one is still held
                    EXPECT_EQ(before_next, 0U);
                    EXPECT_GE(median, 100.0);
                } else {
                    // These clips never reorder: no hold, with or without DISABLE_DPB.
                    EXPECT_EQ(pictures, fixture->units.size());
                    EXPECT_EQ(before_next, fixture->units.size());
                    EXPECT_LT(latencies.back(), 50.0);
                }
                if (variant == 2) {
                    EXPECT_NE(controls.find("enable=S_CTRL:"), std::string::npos) << controls; // refused
                    EXPECT_NE(controls.find("zero=S_CTRL:"), std::string::npos) << controls;
                }
            }
        }
    }
}

// The hold matrix through StatefulDecoder for clip files named in
// AA_GPU_HW_HOLD_CLIPS (colon-separated; .h265/.hevc is H.265): 30 AUs 100 ms
// apart, with the session's gated input mode and with no controls, then the
// drain by an empty buffer. Per run: the largest hold (newest AU queued minus
// the picture's own), the latency from QBUF to DQBUF (AU 1 left out: it waits
// for the capture setup), and the time from the flush to the EOS event. A stream
// whose parameter sets prove decode order and one reference (DpbVerdict) must
// have no hold with the gated mode. The complete-frame-only run (DPB kept) is
// measured too: it shows what the stricter gate gives up for streams it keeps
// the buffer for (several references, an x265 picture buffer of three).
TEST(Hardware, MeasuresTheHoldOfClipFiles) {
    AA_HW_OR_SKIP();
    const char* list = std::getenv("AA_GPU_HW_HOLD_CLIPS");
    if (list == nullptr) {
        GTEST_SKIP() << "AA_GPU_HW_HOLD_CLIPS not set";
    }
    std::vector<std::string> paths;
    for (std::string rest = list; !rest.empty();) {
        const auto colon = rest.find(':');
        paths.push_back(rest.substr(0, colon));
        rest = colon == std::string::npos ? std::string{} : rest.substr(colon + 1);
    }
    for (const auto& path : paths) {
        const bool hevc = path.ends_with(".h265") || path.ends_with(".hevc");
        const VideoCodec codec = hevc ? VideoCodec::h265 : VideoCodec::h264;
        const auto bytes = hardware::read(path);
        std::vector<std::vector<std::uint8_t>> units;
        for (const auto& unit : gpu_probe::split_access_units(bytes, hevc ? gpu_probe::Codec::h265 : gpu_probe::Codec::h264)) {
            units.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(unit.begin),
                               bytes.begin() + static_cast<std::ptrdiff_t>(unit.end));
        }
        ASSERT_FALSE(units.empty()) << path;
        units.resize(std::min<std::size_t>(units.size(), 30));
        const auto info = inspect_access_unit(codec, units.front());
        ASSERT_TRUE(info.sequence) << path;
        const bool proven = info.dpb == DpbVerdict::skippable;
        for (const Mode mode : {Mode::gated, Mode::complete_frames, Mode::legacy}) {
            const auto requested = input_mode(mode, codec, units.front());
            auto opened = v4l2::StatefulDecoder::open(platform().device, kDecoderDevice, codec, 6, 4U * 1024U * 1024U,
                                                      requested);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<v4l2::StatefulDecoder>>(opened));
            auto& decoder = *std::get<std::unique_ptr<v4l2::StatefulDecoder>>(opened);
            std::map<std::uint64_t, std::chrono::steady_clock::time_point> sent;
            std::vector<double> latencies;
            std::uint64_t newest = 0;
            long max_hold = 0;
            unsigned pictures = 0;
            unsigned last = 0;
            double eos_after_flush_ms = -1;
            std::optional<std::chrono::steady_clock::time_point> flushed;
            const auto service = [&](std::chrono::milliseconds window) {
                const auto until = std::chrono::steady_clock::now() + window;
                while (std::chrono::steady_clock::now() < until) {
                    bool flag = false;
                    while (decoder.dequeue_output(flag) == v4l2::Io::ok) {
                    }
                    v4l2::Event event;
                    while (decoder.dequeue_event(event) == v4l2::Io::ok) {
                        if (event.source_change && !decoder.capture_streaming()) {
                            ASSERT_TRUE(std::holds_alternative<v4l2::CaptureSetup>(decoder.setup_capture(4)));
                        }
                        if (event.end_of_stream && flushed && eos_after_flush_ms < 0) {
                            eos_after_flush_ms = std::chrono::duration<double, std::milli>(
                                                     std::chrono::steady_clock::now() - *flushed)
                                                     .count();
                        }
                    }
                    v4l2::Dequeued buffer;
                    while (decoder.dequeue_capture(buffer) == v4l2::Io::ok) {
                        last += buffer.last ? 1U : 0U;
                        if (buffer.bytesused != 0) {
                            ++pictures;
                            if (!flushed) {
                                max_hold = std::max(max_hold, static_cast<long>(newest - buffer.timestamp));
                            }
                            if (buffer.timestamp != 1 && !flushed) {
                                latencies.push_back(std::chrono::duration<double, std::milli>(
                                                        std::chrono::steady_clock::now() - sent[buffer.timestamp])
                                                        .count());
                            }
                        }
                        if (!buffer.last) {
                            ASSERT_EQ(decoder.queue_capture(buffer.index), v4l2::Io::ok);
                        }
                    }
                    std::this_thread::sleep_for(250us);
                }
            };
            for (std::size_t i = 0; i < units.size(); ++i) {
                newest = i + 1;
                sent[newest] = std::chrono::steady_clock::now();
                // A reordering stream keeps OUTPUT buffers longer: wait for one.
                v4l2::Io queued = decoder.queue_output(units[i], newest);
                for (int tries = 0; queued == v4l2::Io::again && tries < 2000; ++tries) {
                    service(1ms);
                    queued = decoder.queue_output(units[i], newest);
                }
                ASSERT_EQ(queued, v4l2::Io::ok) << decoder.last_error();
                service(100ms);
            }
            const unsigned before_flush = pictures;
            flushed = std::chrono::steady_clock::now();
            v4l2::Io flush = decoder.queue_output({}, 999);
            for (int tries = 0; flush == v4l2::Io::again && tries < 2000; ++tries) {
                service(1ms);
                flush = decoder.queue_output({}, 999);
            }
            ASSERT_EQ(flush, v4l2::Io::ok) << decoder.last_error();
            service(300ms);
            std::sort(latencies.begin(), latencies.end());
            const auto at = [&](double q) {
                return latencies.empty() ? -1.0 : latencies[static_cast<std::size_t>(q * static_cast<double>(latencies.size() - 1))];
            };
            std::cout << "[hw] clip " << std::filesystem::path{path}.filename().string() << " poc_type "
                      << (info.order.poc_type ? int{*info.order.poc_type} : -1) << " max_num_reorder "
                      << (info.order.max_num_reorder ? static_cast<long>(*info.order.max_num_reorder) : -1L)
                      << " max_references "
                      << (info.order.max_references ? static_cast<long>(*info.order.max_references) : -1L)
                      << " dpb_gate " << dpb_verdict_name(info.dpb) << " | " << mode_name(mode) << " complete_frames "
                      << v4l2::control_result_name(decoder.input_mode().complete_frames) << " disable_dpb "
                      << v4l2::control_result_name(decoder.input_mode().disable_dpb) << ": hold " << max_hold
                      << " pictures " << before_flush << "+" << (pictures - before_flush) << "/" << units.size()
                      << " latency_ms p50 " << at(0.5) << " max " << at(1.0) << " eos_after_flush_ms "
                      << eos_after_flush_ms << " last " << last << std::endl;
            EXPECT_EQ(pictures, units.size()) << path; // the drain brings out the rest
            if (mode == Mode::gated && proven) {
                EXPECT_EQ(max_hold, 0) << path;
                EXPECT_EQ(before_flush, units.size()) << path;
            }
        }
    }
}

// §8 "Decoder input mode": the controls change no layout fact the allowlist
// and the pool budget rely on. Every known IDR class opens without controls and
// with both, and MIN_BUFFERS, the granted count, the pitch, the plane offsets
// and the allocation sizes are the same.
TEST(Hardware, TheInputModeKeepsTheCaptureLayout) {
    AA_HW_OR_SKIP();
    for (const KnownIdr& idr : known_idrs()) {
        std::vector<v4l2::CaptureSetup> setups;
        for (const v4l2::InputMode mode : {v4l2::InputMode{false, false}, v4l2::InputMode{true, true}}) {
            auto opened = v4l2::StatefulDecoder::open(platform().device, kDecoderDevice, idr.codec, 4,
                                                      4U * 1024U * 1024U, mode);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<v4l2::StatefulDecoder>>(opened));
            auto& decoder = *std::get<std::unique_ptr<v4l2::StatefulDecoder>>(opened);
            if (mode.complete_frames) {
                ASSERT_EQ(decoder.input_mode().complete_frames, v4l2::ControlResult::applied);
                ASSERT_EQ(decoder.input_mode().disable_dpb, v4l2::ControlResult::applied);
            }
            ASSERT_EQ(decoder.queue_output(idr.access_unit, 1), v4l2::Io::ok);
            ASSERT_EQ(decoder.queue_output({}, 2), v4l2::Io::ok);
            const auto until = std::chrono::steady_clock::now() + 1s;
            std::optional<v4l2::CaptureSetup> setup;
            while (!setup && std::chrono::steady_clock::now() < until) {
                bool flag = false;
                while (decoder.dequeue_output(flag) == v4l2::Io::ok) {
                }
                v4l2::Event event;
                while (decoder.dequeue_event(event) == v4l2::Io::ok) {
                    if (event.source_change && !setup) {
                        auto captured = decoder.setup_capture(4);
                        ASSERT_TRUE(std::holds_alternative<v4l2::CaptureSetup>(captured));
                        setup = std::get<v4l2::CaptureSetup>(std::move(captured));
                    }
                }
                std::this_thread::sleep_for(1ms);
            }
            ASSERT_TRUE(setup) << idr.width << 'x' << idr.height;
            setups.push_back(std::move(*setup));
        }
        const auto& legacy = setups[0].pool;
        const auto& controlled = setups[1].pool;
        SCOPED_TRACE(testing::Message() << (idr.codec == VideoCodec::h264 ? "H.264 " : "H.265 ") << idr.width << 'x'
                                        << idr.height);
        EXPECT_EQ(setups[0].min_buffers, setups[1].min_buffers);
        EXPECT_EQ(setups[0].granted, setups[1].granted);
        EXPECT_EQ(setups[0].pixelformat, setups[1].pixelformat);
        EXPECT_EQ(legacy.coded_width, controlled.coded_width);
        EXPECT_EQ(legacy.coded_height, controlled.coded_height);
        EXPECT_EQ(legacy.visible, controlled.visible);
        ASSERT_EQ(legacy.buffers.size(), controlled.buffers.size());
        for (std::size_t i = 0; i < legacy.buffers.size(); ++i) {
            ASSERT_EQ(legacy.buffers[i].planes.size(), controlled.buffers[i].planes.size());
            for (std::size_t plane = 0; plane < legacy.buffers[i].planes.size(); ++plane) {
                EXPECT_EQ(legacy.buffers[i].planes[plane].reported_offset, controlled.buffers[i].planes[plane].reported_offset);
                EXPECT_EQ(legacy.buffers[i].planes[plane].reported_pitch, controlled.buffers[i].planes[plane].reported_pitch);
                EXPECT_EQ(legacy.buffers[i].planes[plane].allocation_size,
                          controlled.buffers[i].planes[plane].allocation_size);
            }
        }
        const auto& plane1 = controlled.buffers.front().planes.back();
        std::cout << "[hw] layout " << (idr.codec == VideoCodec::h264 ? "H.264 " : "H.265 ") << idr.width << 'x'
                  << idr.height << ": min " << setups[1].min_buffers << " pitch " << plane1.reported_pitch << " plane1_offset "
                  << plane1.reported_offset << " allocation " << plane1.allocation_size << " same with and without controls"
                  << std::endl;
    }
}

// §8 step 4: what a stream does after the known IDR and the restart: a second
// SOURCE_CHANGE (and after which AU), and how many AUs each picture is held.
// The controls are set on the open and must survive the restart. The baseline
// fixture is POC type 0 with max_num_reorder_frames 0 and one reference: with
// DISABLE_DPB (its SPS proves both) it has no hold; with the buffer kept, at
// most one.
TEST(Hardware, MeasuresWhichStreamsKeepTheKnownPoolAndTheirHold) {
    AA_HW_OR_SKIP();
    constexpr std::size_t kUnits = 10;
    const auto encoded = clip(VideoCodec::h264, 1280, 720, kUnits);
    const auto fixture = clip_from_file(AA_GPU_TEST_FIXTURE_720P, 1280, 720);
    ASSERT_NE(encoded, nullptr);
    ASSERT_NE(fixture, nullptr);
    const KnownIdr* known = find_known_idr(VideoCodec::h264, 8, 1280, 720);
    ASSERT_NE(known, nullptr);
    struct Stream {
        const char* name;
        const Clip* clip;
        v4l2::InputMode mode;
        unsigned hold; // AUs a picture waits for
    };
    const auto gated = [](const Clip& clip) { return input_mode(Mode::gated, VideoCodec::h264, clip.units.front()); };
    ASSERT_TRUE(gated(*encoded).disable_dpb);
    ASSERT_TRUE(gated(*fixture).disable_dpb); // POC 0, reorder 0, one reference
    for (const auto& [name, stream, mode, hold] :
         {Stream{"x264 BT.709 clip, gated", encoded.get(), gated(*encoded), 0},
          Stream{"720p baseline fixture, gated", fixture.get(), gated(*fixture), 0},
          Stream{"720p baseline fixture, complete frames, DPB kept", fixture.get(), v4l2::InputMode{true, false}, 1},
          Stream{"x264 BT.709 clip, no controls", encoded.get(), v4l2::InputMode{false, false}, 1},
          Stream{"720p baseline fixture, no controls", fixture.get(), v4l2::InputMode{false, false}, 2}}) {
        auto opened = v4l2::StatefulDecoder::open(platform().device, kDecoderDevice, VideoCodec::h264, 6,
                                                  4U * 1024U * 1024U, mode);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<v4l2::StatefulDecoder>>(opened));
        auto& decoder = *std::get<std::unique_ptr<v4l2::StatefulDecoder>>(opened);
        ASSERT_EQ(decoder.queue_output(known->access_unit, 1), v4l2::Io::ok);
        ASSERT_EQ(decoder.queue_output({}, 2), v4l2::Io::ok);
        std::uint32_t min_buffers = 0;
        unsigned known_pictures = 0;
        unsigned pictures = 0;
        long change_after_au = -1;
        std::size_t sent = 0;
        const auto service = [&](std::chrono::milliseconds window, bool restarted) {
            const auto until = std::chrono::steady_clock::now() + window;
            while (std::chrono::steady_clock::now() < until) {
                bool flag = false;
                while (decoder.dequeue_output(flag) == v4l2::Io::ok) {
                }
                v4l2::Event event;
                while (decoder.dequeue_event(event) == v4l2::Io::ok) {
                    if (!event.source_change) {
                        continue;
                    }
                    if (restarted && change_after_au < 0) {
                        change_after_au = static_cast<long>(sent);
                    } else if (!decoder.capture_streaming()) {
                        auto setup = decoder.setup_capture(4);
                        ASSERT_TRUE(std::holds_alternative<v4l2::CaptureSetup>(setup));
                        min_buffers = std::get<v4l2::CaptureSetup>(setup).min_buffers;
                    }
                }
                v4l2::Dequeued buffer;
                while (decoder.dequeue_capture(buffer) == v4l2::Io::ok) {
                    if (buffer.bytesused != 0) {
                        ++(restarted ? pictures : known_pictures);
                    }
                    if (restarted) {
                        ASSERT_EQ(decoder.queue_capture(buffer.index), v4l2::Io::ok);
                    }
                }
                std::this_thread::sleep_for(1ms);
            }
        };
        service(500ms, false);
        ASSERT_EQ(known_pictures, 1U);
        ASSERT_TRUE(decoder.restart());
        std::string out_after;
        for (std::size_t i = 0; i < kUnits; ++i) {
            ASSERT_EQ(decoder.queue_output(stream->units[i], 16 + i), v4l2::Io::ok);
            sent = i + 1;
            service(100ms, true);
            out_after += std::to_string(pictures) + ' ';
            if (mode.complete_frames) { // at most `hold`
                EXPECT_GE(pictures + hold, sent) << name << " after AU " << sent;
                EXPECT_LE(pictures, sent) << name << " after AU " << sent;
            } else { // the E15 measurement, exactly
                EXPECT_EQ(pictures, sent > hold ? sent - hold : 0U) << name << " after AU " << sent;
            }
        }
        ASSERT_EQ(decoder.queue_output({}, 2), v4l2::Io::ok);
        service(500ms, true);
        std::cout << "[hw] known IDR (min " << min_buffers << ") -> " << name << ": SOURCE_CHANGE after AU "
                  << change_after_au << ", pictures out after AU 1.." << kUnits << ": " << out_after
                  << "total with flush " << pictures << std::endl;
        EXPECT_EQ(change_after_au, -1);
        EXPECT_EQ(pictures, kUnits) << name; // the flush brings out the rest
    }
}

// The repository's 720p baseline fixture, with no colour description (as phones
// often send) and POC type 0: it opens, keeps the pool and its pixels match.
TEST(Hardware, TheBaselineFixtureOpensAndDecodes) {
    AA_HW_OR_SKIP();
    const auto fixture = clip_from_file(AA_GPU_TEST_FIXTURE_720P, 1280, 720);
    ASSERT_NE(fixture, nullptr);
    Presenter run;
    ASSERT_TRUE(run.open(run.runtime(), run.config(VideoCodec::h264, 1280, 720)));
    const bool decoded = run.decode_all(fixture->units, fixture->references);
    run.print_events();
    const auto report = run.session->report();
    ASSERT_TRUE(decoded) << report.last_refusal << " published " << report.pictures_published;
    EXPECT_EQ(report.opens, 1U) << report.last_refusal;
    EXPECT_EQ(report.pictures_published, fixture->units.size());
    std::cout << "[hw] baseline fixture: compared " << run.pixels.compared << " psnr_min " << run.pixels.whole
              << " edge_min " << run.pixels.edge << std::endl;
    EXPECT_GE(run.pixels.whole, 50.0);
    EXPECT_GE(run.pixels.edge, 50.0);
}

// #300 "still to measure": V4L2_DEC_CMD_STOP on the single known IDR. Record only.
TEST(Hardware, MeasuresDecoderStopOnTheSingleKnownIdr) {
    AA_HW_OR_SKIP();
    for (const auto codec : {VideoCodec::h264, VideoCodec::h265}) {
        const KnownIdr* idr = find_known_idr(codec, 8, 1920, 1080);
        ASSERT_NE(idr, nullptr);
        auto opened = v4l2::StatefulDecoder::open(platform().device, kDecoderDevice, codec, 4, 4U * 1024U * 1024U);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<v4l2::StatefulDecoder>>(opened));
        auto& decoder = *std::get<std::unique_ptr<v4l2::StatefulDecoder>>(opened);
        ASSERT_EQ(decoder.queue_output(idr->access_unit, 1), v4l2::Io::ok);
        unsigned pictures = 0;
        unsigned last = 0;
        unsigned eos = 0;
        bool stopped = false;
        const auto started = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - started < 3s) {
            bool flag = false;
            while (decoder.dequeue_output(flag) == v4l2::Io::ok) {
            }
            v4l2::Event event;
            while (decoder.dequeue_event(event) == v4l2::Io::ok) {
                eos += event.end_of_stream ? 1U : 0U;
                if (event.source_change && !decoder.capture_streaming()) {
                    ASSERT_TRUE(std::holds_alternative<v4l2::CaptureSetup>(decoder.setup_capture(4)));
                }
            }
            if (decoder.capture_streaming() && !stopped) {
                ASSERT_EQ(decoder.decoder_stop(), v4l2::Io::ok) << decoder.last_error();
                stopped = true;
            }
            v4l2::Dequeued buffer;
            while (decoder.dequeue_capture(buffer) == v4l2::Io::ok) {
                pictures += buffer.bytesused != 0 ? 1U : 0U;
                last += buffer.last ? 1U : 0U;
                if (!buffer.last) {
                    ASSERT_EQ(decoder.queue_capture(buffer.index), v4l2::Io::ok);
                }
            }
            std::this_thread::sleep_for(1ms);
        }
        std::cout << "[hw] CMD_STOP on the known " << (codec == VideoCodec::h264 ? "H.264" : "H.265")
                  << " IDR: stopped " << stopped << " pictures " << pictures << " last " << last << " eos " << eos
                  << " outputs_queued " << decoder.outputs_queued() << std::endl;
    }
}

// §8: a changed configuration detected before submission, with other
// parameter sets of the same size; pictures stay pixel-correct.
TEST(Hardware, AChangedParameterSetDrainsAndReopens) {
    AA_HW_OR_SKIP();
    const auto first = clip(VideoCodec::h264, 1280, 720, 20, 'a');
    const auto second = clip(VideoCodec::h264, 1280, 720, 20, 'b', "smpte75");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    std::vector<std::vector<std::uint8_t>> units = first->units;
    units.insert(units.end(), second->units.begin(), second->units.end());
    std::vector<std::vector<std::uint8_t>> references = first->references;
    references.insert(references.end(), second->references.begin(), second->references.end());
    Presenter run;
    ASSERT_TRUE(run.open(run.runtime(), run.config(VideoCodec::h264, 1280, 720)));
    ASSERT_TRUE(run.submit_first_and_wait_for_arm(units.front())) << run.session->report().last_refusal;
    std::uint64_t seen = 0;
    for (std::size_t i = 1; i < units.size(); ++i) {
        ASSERT_TRUE(run.submit(units[i]));
        static_cast<void>(run.pump_until(
            [&] {
                for (const auto frame : run.consume(references)) {
                    seen = std::max(seen, frame);
                }
                return seen + 2 >= run.next_frame;
            },
            2s));
    }
    ASSERT_TRUE(run.session->end_of_stream().has_value());
    ASSERT_TRUE(run.pump_until([&] {
        for (const auto frame : run.consume(references)) {
            seen = std::max(seen, frame);
        }
        return run.session->drained() && seen == units.size();
    }));
    run.print_events();
    const auto report = run.session->report();
    EXPECT_EQ(report.opens, 2U) << report.last_refusal;
    EXPECT_EQ(report.pictures_published, units.size());
    EXPECT_EQ(report.lost_stream_change, 0U);
    std::cout << "[hw] change: compared " << run.pixels.compared << " psnr_min " << run.pixels.whole << std::endl;
    EXPECT_GE(run.pixels.whole, 50.0);
}

// §16 gate 4: a paced 5 s presenter pause with its credits held; at least 95%
// of the expected outputs are decoded meanwhile.
TEST(Hardware, AFiveSecondPresenterPauseKeepsDecoding) {
    AA_HW_OR_SKIP();
    constexpr std::size_t kWarmupUnits = 30;
    constexpr std::size_t kPauseEnd = kWarmupUnits + 150;
    const auto decoded_count = [](const ZeroCopyReport& report) {
        return report.pictures_published + report.dropped_credits;
    };
    for (const auto codec : {VideoCodec::h264, VideoCodec::h265}) {
        const auto fixture = clip(codec, 1280, 720, 210);
        ASSERT_NE(fixture, nullptr);
        Presenter run;
        ASSERT_TRUE(run.open(run.runtime(), run.config(codec, 1280, 720)));
        std::vector<FrameLease> held;
        const auto submit_paced = [&](std::size_t from, std::size_t to, bool hold) {
            auto next = std::chrono::steady_clock::now();
            for (std::size_t i = from; i < to; ++i) {
                if (!run.submit(fixture->units[i])) {
                    return false;
                }
                next += 33ms;
                while (std::chrono::steady_clock::now() < next) {
                    static_cast<void>(run.session->pump(core::Milliseconds{2}));
                    if (hold) {
                        const std::lock_guard lock{run.mutex};
                        for (auto& picture : run.delivered) {
                            if (auto lease = picture.slot->take()) {
                                held.push_back(std::move(*lease));
                            }
                        }
                        run.delivered.clear();
                    } else {
                        static_cast<void>(run.consume(fixture->references));
                    }
                }
            }
            return true;
        };
        ASSERT_TRUE(run.submit_first_and_wait_for_arm(fixture->units.front())) << run.session->report().last_refusal;
        ASSERT_TRUE(submit_paced(1, kWarmupUnits, false));
        // Account for every warm-up output before starting the pause. A late
        // warm-up picture must not contribute to the pause's decoded count.
        ASSERT_TRUE(run.pump_until([&] {
            static_cast<void>(run.consume(fixture->references));
            return decoded_count(run.session->report()) == kWarmupUnits;
        })) << run.session->report().last_refusal;
        ASSERT_TRUE(run.session->pump(core::Milliseconds{0}).has_value());
        static_cast<void>(run.consume(fixture->references));
        const auto before = run.session->report();
        ASSERT_TRUE(submit_paced(kWarmupUnits, kPauseEnd, true)); // 150 AUs: 5 s
        const auto after = run.session->report();
        held.clear(); // never submitted: returned unused
        ASSERT_TRUE(submit_paced(kPauseEnd, fixture->units.size(), false));
        const auto decoded = decoded_count(after) - decoded_count(before);
        std::cout << "[hw] pause: decoded " << decoded << "/150 published " << after.pictures_published
                  << " dropped_credits " << after.dropped_credits << " outstanding_max "
                  << after.pool.leases_outstanding_max << std::endl;
        EXPECT_GE(decoded, 143U); // 95%
        EXPECT_FALSE(run.session->report().worker_fault) << run.session->report().last_refusal;
        EXPECT_GE(run.pixels.whole, 50.0);
    }
}

TEST(Hardware, WritesTheEvidenceEntriesAsAQualificationAllowlist) {
    AA_HW_OR_SKIP();
    const char* out = std::getenv("AA_GPU_HW_ALLOWLIST_OUT");
    if (out == nullptr) {
        GTEST_SKIP() << "AA_GPU_HW_ALLOWLIST_OUT not set";
    }
    std::ofstream{out} << format_qualification_allowlist(evidence_entries());
    const auto parsed = load_qualification_allowlist(out);
    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    ASSERT_EQ(parsed.entries.size(), 8U);
    // Each entry names the module and the decoder library with its identity,
    // and the harness lookup on this platform takes it: an export missing
    // either would only ever be refused (`fingerprint_changed`).
    const auto field = [](const std::string& canonical, std::string_view name) {
        const std::string tag = ";" + std::string{name} + "=";
        const auto at = canonical.find(tag);
        if (at == std::string::npos) {
            return std::string{};
        }
        const auto from = at + tag.size();
        return canonical.substr(from, canonical.find(';', from) - from);
    };
    const LayoutAllowlist allowlist{parsed.entries};
    for (const auto& entry : parsed.entries) {
        const auto label = std::to_string(entry.max_coded_width) + "x" + std::to_string(entry.max_coded_height)
            + (entry.codec == VideoCodec::h264 ? " h264" : " h265");
        EXPECT_FALSE(field(entry.fingerprint, "module").empty()) << label << ": " << entry.fingerprint;
        EXPECT_FALSE(field(entry.fingerprint, "decoder_library").empty()) << label << ": " << entry.fingerprint;
        EXPECT_TRUE(field(entry.fingerprint, "decoder_library_digest").starts_with("fnv1a64:"))
            << label << ": " << entry.fingerprint;
        LayoutQuery query;
        query.platform = platform().fingerprint;
        query.route = entry.route;
        query.codec = entry.codec;
        query.bit_depth = entry.bit_depth;
        query.coded_width = entry.max_coded_width;
        query.coded_height = entry.max_coded_height;
        const auto lookup = allowlist.find_for_qualification_harness(query);
        EXPECT_TRUE(lookup.layout) << label << ": " << (lookup.refusal ? describe(*lookup.refusal) : "");
    }
}


#ifdef AA_GPU_HW_NVDEC_CPU
// #354: the reference display switches paths inside one process. After the
// zero-copy path ran, the nvdec_cpu path (nvv4l2decoder + nvvidconv) failed
// with decode_failed: nvvidconv's VIC transform logged "NVMAP_IOC_DUP_HANDLE
// failed" and "NvVicCompose Failed". The zero-copy decoder had closed the fds
// libv4l2 answers EXPBUF with, which are the library's own, and never freed
// the buffers, so the library still knew them by numbers nvvidconv got next. Three rounds of zero copy then nvdec_cpu on the same
// clip: every nvdec_cpu round must bring out every picture, and a zero-copy
// round must leave no dma-buf behind (NVIDIA's own fds go at REQBUFS(0)).
// The dma-buf descriptors the process holds (decoder buffers, imports).
std::size_t open_dmabufs() {
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator{"/proc/self/fd"}) {
        std::error_code error;
        if (std::filesystem::read_symlink(entry.path(), error).string().starts_with("/dmabuf:")) {
            ++count;
        }
    }
    return count;
}

std::size_t nvdec_cpu_pictures(const Clip& fixture, std::string& failure) {
    std::size_t pictures = 0;
    DecodeConfig config;
    config.caps = protocol::VideoProfile{1280, 720, 30, VideoCodec::h264};
    config.backend = DecodeBackend::nvidia;
    config.on_frame = [&](const DecodedFrame& frame) {
        if (frame.width == 1280 && frame.height == 720 && !frame.i420.empty()) {
            ++pictures;
        }
    };
    auto helper = DecodeHelper::open(std::move(config));
    if (!helper) {
        failure = "open: " + std::string{aa::to_string(helper.error().code())};
        return 0;
    }
    const auto record = [&](const char* stage, ErrorCode code) {
        if (failure.empty()) {
            failure = std::string{stage} + ": " + std::string{aa::to_string(code)};
        }
    };
    std::uint64_t frame = 1;
    for (const auto& unit : fixture.units) {
        ipc::VideoAccessUnit access;
        access.frame = frame;
        access.sequence = frame;
        access.timestamp_ns = frame * 33'333'333;
        access.payload = unit;
        ++frame;
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        for (;;) {
            const auto submitted = helper.value().submit(access);
            if (submitted.has_value()) {
                break;
            }
            if (submitted.error().code() != ErrorCode::ipc_queue_full
                || std::chrono::steady_clock::now() > deadline) {
                record("submit", submitted.error().code());
                break;
            }
            static_cast<void>(helper.value().pump(core::Milliseconds{5}));
        }
        if (const auto pumped = helper.value().pump(core::Milliseconds{0}); !pumped.has_value()) {
            record("pump", pumped.error().code());
        }
    }
    if (const auto ended = helper.value().end_of_stream(); !ended.has_value()) {
        record("end_of_stream", ended.error().code());
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (pictures < fixture.units.size() && failure.empty() && std::chrono::steady_clock::now() < deadline) {
        if (const auto pumped = helper.value().pump(core::Milliseconds{20}); !pumped.has_value()) {
            record("pump", pumped.error().code());
        }
    }
    helper.value().close();
    return pictures;
}

TEST(Hardware, NvdecCpuDecodesAfterTheZeroCopyPathInOneProcess354) {
    AA_HW_OR_SKIP();
    const auto fixture = clip(VideoCodec::h264, 1280, 720, 30);
    ASSERT_NE(fixture, nullptr) << "clip generation (gst-launch with x264/x265 and avdec)";
    for (int round = 1; round <= 3; ++round) {
        const auto dmabufs_before = open_dmabufs();
        {
            Presenter run;
            ASSERT_TRUE(run.open(run.runtime(), run.config(VideoCodec::h264, 1280, 720)));
            ASSERT_TRUE(run.decode_all(fixture->units, fixture->references))
                << round << ' ' << run.session->report().last_refusal;
            EXPECT_GE(run.pixels.whole, 50.0) << round;
            run.session->close();
            ASSERT_FALSE(run.state->restart_required()) << round;
        }
        // The decoder's buffers are gone with it, its fds and NVIDIA's own.
        EXPECT_EQ(open_dmabufs(), dmabufs_before) << "round " << round;
        std::string failure;
        const auto pictures = nvdec_cpu_pictures(*fixture, failure);
        std::cout << "[hw] round " << round << " nvdec_cpu pictures " << pictures << "/" << fixture->units.size()
                  << (failure.empty() ? "" : " failure " + failure) << std::endl;
        EXPECT_TRUE(failure.empty()) << "round " << round << ": " << failure;
        EXPECT_EQ(pictures, fixture->units.size()) << "round " << round;
    }
}
#endif // AA_GPU_HW_NVDEC_CPU

} // namespace
} // namespace aa::consumer::gpu
