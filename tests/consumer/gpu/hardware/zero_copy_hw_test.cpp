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

#include <aa/consumer/gpu/PlatformProbe.hpp>
#include <aa/consumer/gpu/QualificationAllowlist.hpp>
#include <aa/consumer/gpu/ZeroCopySession.hpp>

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
#include <thread>

namespace aa::consumer::gpu {
namespace {

using namespace std::chrono_literals;
using display::gpu_import::EglKnownFrameChecker;
using protocol::VideoCodec;

constexpr const char* kEvidenceMultimedia = "39.2.2-20261112230500";
constexpr std::uint64_t kModifier = 0x0300000000606014ULL;
constexpr const char* kEvidence = "#85 layout evidence, probe run probefix-9 (2026-12-02), provisional";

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

struct Clip {
    std::vector<std::vector<std::uint8_t>> units;
    // I420, display order. Converted to RGBA only for the frame compared: whole
    // RGBA clips of every class would take gigabytes of the Jetson's memory.
    std::vector<std::vector<std::uint8_t>> references;
};

bool shell(const std::string& command) {
    const int status = std::system((command + " >/dev/null 2>&1").c_str());
    return status == 0;
}

std::vector<std::uint8_t> read(const std::filesystem::path& path) {
    std::ifstream stream{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
}

// A software-encoded clip and its software decode. Variant 'a' and 'b' have
// the same size and different parameter sets (the probe's choices).
std::unique_ptr<Clip> clip(VideoCodec codec, unsigned width, unsigned height, unsigned frames, char variant = 'a',
                           const char* pattern = "smpte") {
    const std::string name = std::string{codec == VideoCodec::h264 ? "h264" : "h265"} + "-" + std::to_string(width)
        + "x" + std::to_string(height) + "-" + std::to_string(frames) + variant + pattern;
    const char* tmp = std::getenv("TMPDIR");
    const std::filesystem::path directory = std::filesystem::path{tmp != nullptr ? tmp : "/tmp"} / "aa-gpu-hw";
    std::filesystem::create_directories(directory);
    const auto stream = directory / (name + (codec == VideoCodec::h264 ? ".h264" : ".h265"));
    const auto raw = directory / (name + ".i420");
    const bool h264 = codec == VideoCodec::h264;
    const std::string encoder = h264
        ? std::string{"x264enc pass=quant speed-preset=ultrafast tune=zerolatency bframes=0 key-int-max=60 quantizer="}
            + (variant == 'a' ? "22 ! video/x-h264,profile=main" : "34 ! video/x-h264,profile=high") + " ! h264parse"
        : std::string{"x265enc speed-preset=ultrafast tune=zerolatency key-int-max=60 option-string=bframes=0:"}
            + (variant == 'a' ? "qp=22" : "qp=34:sao=0:cbqpoffs=2") + " ! h265parse";
    const std::string caps = std::string{"video/x-"} + (h264 ? "h264" : "h265") + ",stream-format=byte-stream,alignment=au";
    const std::string source = "gst-launch-1.0 -q videotestsrc num-buffers=" + std::to_string(frames)
        + " pattern=" + pattern + " horizontal-speed=4 ! video/x-raw,format=I420,width=" + std::to_string(width)
        + ",height=" + std::to_string(height) + ",framerate=30/1,colorimetry=bt709 ! " + encoder + " ! " + caps
        + " ! filesink location=" + stream.string();
    const std::string decode = "gst-launch-1.0 -q filesrc location=" + stream.string() + " ! "
        + (h264 ? "h264parse ! avdec_h264" : "h265parse ! avdec_h265")
        + " ! videoconvert ! video/x-raw,format=I420 ! filesink location=" + raw.string();
    if (!shell(source) || !shell(decode)) {
        return nullptr;
    }
    const auto bytes = read(stream);
    const auto reference = read(raw);
    std::filesystem::remove(stream);
    std::filesystem::remove(raw);
    auto result = std::make_unique<Clip>();
    const auto split = gpu_probe::split_access_units(bytes, h264 ? gpu_probe::Codec::h264 : gpu_probe::Codec::h265);
    for (const auto& unit : split) {
        result->units.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(unit.begin),
                                   bytes.begin() + static_cast<std::ptrdiff_t>(unit.end));
    }
    const std::size_t frame = std::size_t{width} * height * 3 / 2;
    for (std::size_t at = 0; at + frame <= reference.size(); at += frame) {
        result->references.emplace_back(reference.begin() + static_cast<std::ptrdiff_t>(at),
                                        reference.begin() + static_cast<std::ptrdiff_t>(at + frame));
    }
    if (result->units.size() != frames || result->references.size() != frames) {
        return nullptr;
    }
    return result;
}

// A committed H.264 fixture and its software decode.
std::unique_ptr<Clip> clip_from_file(const std::string& path, unsigned width, unsigned height) {
    const char* tmp = std::getenv("TMPDIR");
    const std::filesystem::path directory = std::filesystem::path{tmp != nullptr ? tmp : "/tmp"} / "aa-gpu-hw";
    std::filesystem::create_directories(directory);
    const auto raw = directory / "fixture.i420";
    if (!shell("gst-launch-1.0 -q filesrc location=" + path
               + " ! h264parse ! avdec_h264 ! videoconvert ! video/x-raw,format=I420 ! filesink location="
               + raw.string())) {
        return nullptr;
    }
    const auto bytes = read(path);
    const auto reference = read(raw);
    std::filesystem::remove(raw);
    auto result = std::make_unique<Clip>();
    for (const auto& unit : gpu_probe::split_access_units(bytes, gpu_probe::Codec::h264)) {
        result->units.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(unit.begin),
                                   bytes.begin() + static_cast<std::ptrdiff_t>(unit.end));
    }
    const std::size_t frame = std::size_t{width} * height * 3 / 2;
    for (std::size_t at = 0; at + frame <= reference.size(); at += frame) {
        result->references.emplace_back(reference.begin() + static_cast<std::ptrdiff_t>(at),
                                        reference.begin() + static_cast<std::ptrdiff_t>(at + frame));
    }
    if (result->units.empty() || result->units.size() != result->references.size()) {
        return nullptr;
    }
    return result;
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
    // Feeds AU after AU, letting each pass bring out a picture before the next:
    // the decoder holds one or two pictures, depending on the stream, until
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
            if (!submit(units[i])) {
                return false;
            }
            // The first AU is held until the handle is armed (§8): AUs queued
            // behind it would reach the decoder in one burst, and the one-slot
            // mailbox would supersede pictures before they are compared.
            const std::uint64_t before = last_seen;
            static_cast<void>(pump_until(
                [&] {
                    take();
                    return i == 0 ? session->report().opens != 0 : last_seen > before;
                },
                i == 0 ? 2s : 100ms));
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
    ASSERT_TRUE(run.pump_until([&] { return run.session->report().worker_fault.has_value(); }));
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
        ASSERT_TRUE(run.submit(fixture->units[0]));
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
// (§8 steps 1-2). Asserts the behaviour the open sequence relies on (E15).
TEST(Hardware, MeasuresWhatBringsOutASingleKnownIdr) {
    AA_HW_OR_SKIP();
    enum class Then { nothing, flush, same_again, delimiter };
    for (const auto codec : {VideoCodec::h264, VideoCodec::h265}) {
        const KnownIdr* idr = find_known_idr(codec, 8, 1280, 720);
        ASSERT_NE(idr, nullptr);
        for (const auto then : {Then::nothing, Then::flush, Then::same_again, Then::delimiter}) {
            auto opened = v4l2::StatefulDecoder::open(platform().device, kDecoderDevice, codec, 4, 4U * 1024U * 1024U);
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
            std::cout << "[hw] known " << (codec == VideoCodec::h264 ? "H.264" : "H.265") << " IDR " << name
                      << ": source_change_ms " << source_at << " first_picture_ms " << picture_at << " pictures "
                      << pictures << " eos_ms " << eos_at << " later_flush_ms " << flush_at << " outputs_back "
                      << returned << " queued " << decoder.outputs_queued() << std::endl;
            SCOPED_TRACE(name);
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

// Whether a stream picture comes out before the next access unit is queued:
// AUs 100 ms apart, plain, with the public display-delay controls set to 0, and
// with an access-unit delimiter in its own buffer after each AU. Asserts the
// measured hold (E15): a change here reopens §8's latency limitation.
TEST(Hardware, MeasuresWhetherAPictureWaitsForTheNextAccessUnit) {
    AA_HW_OR_SKIP();
    for (const auto codec : {VideoCodec::h264, VideoCodec::h265}) {
        for (const char* profile : {"main", "high"}) {
            const auto fixture = clip(codec, 1280, 720, 12, std::string_view{profile} == "main" ? 'a' : 'b');
            ASSERT_NE(fixture, nullptr);
            for (const int variant : {0, 2, 3}) {
                auto opened =
                    v4l2::StatefulDecoder::open(platform().device, kDecoderDevice, codec, 6, 4U * 1024U * 1024U);
                ASSERT_TRUE(std::holds_alternative<std::unique_ptr<v4l2::StatefulDecoder>>(opened));
                auto& decoder = *std::get<std::unique_ptr<v4l2::StatefulDecoder>>(opened);
                std::string controls = "none";
                if (variant == 2) {
                    const bool enabled = decoder.set_control(V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY_ENABLE, 1)
                        == v4l2::Io::ok;
                    const bool zero = decoder.set_control(V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY, 0) == v4l2::Io::ok;
                    controls = std::string{"display_delay enable="} + (enabled ? "ok" : decoder.last_error())
                        + " zero=" + (zero ? "ok" : decoder.last_error());
                }
                std::vector<long> latencies;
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
                                latencies.push_back(static_cast<long>(
                                    std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - sent[buffer.timestamp])
                                        .count()));
                            }
                            ASSERT_EQ(decoder.queue_capture(buffer.index), v4l2::Io::ok);
                        }
                        std::this_thread::sleep_for(500us);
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
                std::cout << "[hw] hold " << (codec == VideoCodec::h264 ? "H.264 " : "H.265 ") << profile
                          << (variant == 0 ? " plain" : variant == 3 ? " delimiter buffer" : " ") << " " << controls
                          << ": pictures " << pictures << "/" << fixture->units.size() << " out_before_next_au "
                          << before_next << " latency_ms median "
                          << (latencies.empty() ? -1 : latencies[latencies.size() / 2]) << std::endl;
                EXPECT_EQ(pictures, fixture->units.size() - 1); // the last one is still held
                EXPECT_EQ(before_next, 0U);
                ASSERT_FALSE(latencies.empty());
                EXPECT_GE(latencies[latencies.size() / 2], 100);
                if (variant == 2) {
                    EXPECT_NE(controls.find("enable=S_CTRL:"), std::string::npos) << controls; // refused
                    EXPECT_NE(controls.find("zero=S_CTRL:"), std::string::npos) << controls;
                }
            }
        }
    }
}

// §8 step 4: what a stream does after the known IDR and the restart: a second
// SOURCE_CHANGE (and after which AU), and how many AUs each picture is held.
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
        unsigned hold; // AUs a picture waits for
    };
    for (const auto& [name, stream, hold] : {Stream{"x264 BT.709 clip", encoded.get(), 1},
                                             Stream{"720p baseline fixture", fixture.get(), 2}}) {
        auto opened = v4l2::StatefulDecoder::open(platform().device, kDecoderDevice, VideoCodec::h264, 6,
                                                  4U * 1024U * 1024U);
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
            EXPECT_EQ(pictures, sent > hold ? sent - hold : 0U) << name << " after AU " << sent;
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
    std::uint64_t seen = 0;
    for (const auto& unit : units) {
        ASSERT_TRUE(run.submit(unit));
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
    for (const auto codec : {VideoCodec::h264, VideoCodec::h265}) {
        const auto fixture = clip(codec, 1280, 720, 210);
        ASSERT_NE(fixture, nullptr);
        Presenter run;
        ASSERT_TRUE(run.open(run.runtime(), run.config(codec, 1280, 720)));
        std::vector<FrameLease> held;
        const auto submit_paced = [&](std::size_t from, std::size_t to, bool hold) {
            auto next = std::chrono::steady_clock::now();
            for (std::size_t i = from; i < to; ++i) {
                ASSERT_TRUE(run.submit(fixture->units[i]));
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
        };
        submit_paced(0, 30, false);
        const auto before = run.session->report();
        submit_paced(30, 180, true); // 150 AUs: 5 s
        const auto after = run.session->report();
        held.clear(); // never submitted: returned unused
        submit_paced(180, 210, false);
        const auto decoded = (after.pictures_published + after.dropped_credits)
            - (before.pictures_published + before.dropped_credits);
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
    EXPECT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.entries.size(), 8U);
}

} // namespace
} // namespace aa::consumer::gpu
