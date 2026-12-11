// SPDX-License-Identifier: GPL-3.0-or-later
// Jetson hardware test of route A in the Qt Quick item (#85 PR 4b-2): the real
// decoder and EGL import behind the display's decode sessions, drawn by the
// zero-copy node in a window and grabbed back, compared with a software decode.
// Skips unless AA_GPU_HW_TESTS=1. With AA_GPU_QUALIFICATION_ALLOWLIST naming an
// allowlist file (aa_gpu_hw_test writes one) it opens that file's provisional
// entries as a qualification run; without it, a production open of the shipped,
// owner-approved allowlist. Opens a 1280x720 window on DISPLAY.
// The aa:: headers first: Qt's `signals` keyword macro would rewrite them.
#include "ZeroCopyDisplay.hpp"
#include "qt_adapter/VideoItem.hpp"

#include "HardwareClips.hpp"

#include <aa/consumer/gpu/ZeroCopyPicture.hpp>

#include <gtest/gtest.h>

#include <QGuiApplication>
#include <QQuickWindow>
#include <QSurfaceFormat>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <thread>

namespace aa::display::quick_video {
namespace {

using namespace std::chrono_literals;
namespace gpu = consumer::gpu;

template<class Done>
bool events_until(Done done, std::chrono::milliseconds budget = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

std::vector<std::uint8_t> rgba_of(const QImage& image) {
    const QImage rgba = image.convertToFormat(QImage::Format_RGBA8888);
    std::vector<std::uint8_t> bytes;
    bytes.reserve(static_cast<std::size_t>(rgba.width()) * static_cast<std::size_t>(rgba.height()) * 4);
    for (int row = 0; row < rgba.height(); ++row) {
        const auto* line = rgba.constScanLine(row);
        bytes.insert(bytes.end(), line, line + rgba.width() * 4);
    }
    return bytes;
}

constexpr unsigned kWidth = 1280;
constexpr unsigned kHeight = 720;
constexpr unsigned kStrip = 8; // the edge strips: bottom rows, right columns

bool hardware_requested() {
    const char* enabled = std::getenv("AA_GPU_HW_TESTS");
    return enabled != nullptr && std::string_view{enabled} == "1";
}

// The operator's provisional file, or none: the shipped allowlist.
std::optional<std::string> qualification_file() {
    const char* path = std::getenv("AA_GPU_QUALIFICATION_ALLOWLIST");
    return path != nullptr ? std::optional<std::string>{path} : std::nullopt;
}

// A 720p window with the zero-copy item and a real decode session feeding it.
struct Rig {
    std::mutex mutex;
    std::vector<gpu_import::PresenterEvent> events;
    std::vector<std::string> faults;
    std::vector<std::string> lines;
    std::vector<consumer::DecodeCompletion> completions;
    std::shared_ptr<const gpu::hardware::Clip> fixture;
    QQuickWindow window;
    VideoItem* item{};
    std::shared_ptr<ZeroCopyScene> scene;
    std::unique_ptr<DecodeSession> session;
    std::uint64_t latest{};

    void start(unsigned frames, std::shared_ptr<const gpu::hardware::Clip> clip_override = {}) {
        const protocol::VideoProfile profile{kWidth, kHeight, 30};
        const auto file = qualification_file();
        auto prepared = zero_copy::prepare(file, std::span{&profile, 1}, /*enable_prewarm=*/true);
        ASSERT_TRUE(std::holds_alternative<zero_copy::Setup>(prepared))
            << std::get<zero_copy::SetupFailure>(prepared).message;
        auto& setup = std::get<zero_copy::Setup>(prepared);
        ASSERT_EQ(setup.qualification, file.has_value());
        ASSERT_EQ(setup.runtime.admission, file ? gpu::OpenAdmission::qualification_harness
                                                : gpu::OpenAdmission::production);
        std::cout << "[hw] admission " << (file ? "qualification_harness (file)" : "production (shipped allowlist)")
                  << std::endl;
        fixture = clip_override ? std::move(clip_override)
                                : gpu::hardware::clip(protocol::VideoCodec::h264, kWidth, kHeight, frames);
        ASSERT_NE(fixture, nullptr);
        window.setColor(Qt::black);
        window.resize(kWidth, kHeight);
        item = new VideoItem(window.contentItem());
        item->setSize(QSizeF(kWidth, kHeight));
        item->enable_zero_copy(
            [this](const gpu_import::PresenterEvent& event) {
                const std::lock_guard lock{mutex};
                events.push_back(event);
            },
            [this](std::string_view cause) {
                const std::lock_guard lock{mutex};
                faults.emplace_back(cause);
            });
        window.show();
        ASSERT_TRUE(events_until([&] { return window.isExposed() && window.isSceneGraphInitialized(); }));
        scene = item->zero_copy_scene();
        zero_copy::SessionHooks hooks;
        hooks.on_event = [this](std::string line) {
            const std::lock_guard lock{mutex};
            lines.push_back(std::move(line));
        };
        hooks.on_detach = [presenter = scene](std::uint64_t generation) { presenter->presenter().detach(generation); };
        consumer::DecodeConfig config;
        config.caps = profile;
        config.on_completion = [this](const consumer::DecodeCompletion& completion) {
            const std::lock_guard lock{mutex};
            completions.push_back(completion);
        };
        config.on_frame = [this](const consumer::DecodedFrame& frame) {
            latest = frame.frame;
            item->publish(frame);
        };
        auto opened = zero_copy::decode_sessions(setup.runtime, hooks)(config);
        ASSERT_TRUE(opened.has_value());
        session = std::move(opened.value());
    }
    bool submit(std::size_t index) {
        ipc::VideoAccessUnit unit;
        unit.frame = index + 1;
        unit.sequence = index + 1;
        unit.timestamp_ns = (index + 1) * 33'000'000;
        unit.payload = fixture->units[index];
        return session->submit(unit).has_value();
    }
    // The swaps Qt queued: a grab renders on its own path and never counts.
    std::vector<gpu_import::PresenterEvent> queued() {
        const std::lock_guard lock{mutex};
        std::vector<gpu_import::PresenterEvent> result;
        for (const auto& event : events) {
            if (event.stage == gpu_import::PresenterEvent::Stage::queued) {
                result.push_back(event);
            }
        }
        return result;
    }
    bool swapped(std::uint64_t frame) {
        const auto all = queued();
        return std::any_of(all.begin(), all.end(), [frame](const auto& event) { return event.picture.frame == frame; });
    }
    // Submits AU `index` and waits until its own picture (frame index + 1) was
    // delivered and its swap queued: with complete frames the decoder holds
    // none (docs/gpu-video.md §8 "Decoder input mode").
    bool step(std::size_t index) {
        return submit(index) && events_until([&] {
                   static_cast<void>(session->pump(core::Milliseconds{2}));
                   return latest == index + 1 && swapped(index + 1);
               });
    }
    std::size_t lines_with(const std::string& first, const std::string& second) {
        const std::lock_guard lock{mutex};
        std::size_t found = 0;
        for (const auto& line : lines) {
            found += line.find(first) != std::string::npos && line.find(second) != std::string::npos ? 1U : 0U;
        }
        return found;
    }
    // Waits, with the event loop running, for the session's owner to finish.
    bool retired(std::chrono::milliseconds budget) {
        return events_until([] { return gpu::GpuPathState::process()->join_retired(0ms) == 0; }, budget);
    }
};

TEST(ZeroCopyQuickHardware, TheItemPaintsTheDecodersAllocationPixelExactly) {
    if (!hardware_requested()) {
        GTEST_SKIP() << "set AA_GPU_HW_TESTS=1 on the Jetson";
    }
    constexpr unsigned kFrames = 60;
    Rig rig;
    rig.start(kFrames);
    ASSERT_FALSE(HasFatalFailure());

    double psnr_min = 1e9;
    double bottom_min = 1e9;
    double right_min = 1e9;
    unsigned compared = 0;
    for (std::size_t i = 0; i < kFrames; ++i) {
        ASSERT_TRUE(rig.step(i)) << i << (rig.session->report().worker_fault ? " worker fault" : "");
        const QImage grabbed = rig.window.grabWindow();
        ASSERT_EQ(grabbed.size(), QSize(kWidth, kHeight));
        const auto pixels = rgba_of(grabbed);
        const auto expected = gpu_probe::i420_to_rgba(rig.fixture->references[i].data(), kWidth, kHeight,
                                                      gpu_probe::Matrix::bt709);
        const auto psnr = [&](unsigned x, unsigned y) {
            return gpu_probe::psnr_rgba(pixels, expected, kWidth, kHeight, x, y, kWidth, kHeight);
        };
        psnr_min = std::min(psnr_min, psnr(0, 0));
        bottom_min = std::min(bottom_min, psnr(0, kHeight - kStrip));
        right_min = std::min(right_min, psnr(kWidth - kStrip, 0));
        ++compared;
        static_cast<void>(events_until([] { return false; }, 20ms)); // real swaps and fences
    }
    ASSERT_TRUE(rig.session->end_of_stream().has_value());
    ASSERT_TRUE(events_until([&] {
        static_cast<void>(rig.session->pump(core::Milliseconds{2}));
        return rig.latest == kFrames;
    }));
    static_cast<void>(events_until([] { return false; }, 200ms));
    rig.session->close();
    rig.item->clear_upload();
    EXPECT_TRUE(rig.retired(3s));
    static_cast<void>(events_until([] { return false; }, 100ms));
    EXPECT_FALSE(gpu::GpuPathState::process()->restart_required());
    const auto counters = rig.scene->presenter().counters();
    const auto queued = rig.queued();
    std::cout << "[hw] quick: compared " << compared << " psnr_min " << psnr_min << " bottom_min " << bottom_min
              << " right_min " << right_min << " published " << counters.published << " queued " << queued.size()
              << " fences " << counters.fences << " finish_proofs " << counters.finish_proofs << " images "
              << counters.images_created << "/" << counters.images_destroyed << " import_failures "
              << counters.import_failures << " quarantined " << counters.quarantined << " decoded "
              << rig.completions.size() << " fence_seen " << rig.lines_with("video_fence_seen", "frame") << std::endl;
    for (const auto& line : rig.lines) {
        if (line.find("\"event\":\"gpu_") != std::string::npos) {
            std::cout << "[hw] " << line << '\n';
        }
    }
    for (const auto& fault : rig.faults) {
        ADD_FAILURE() << "render fault " << fault;
    }
    // No hold: every picture, the last included, was swapped before the end of
    // the stream, once each and in order.
    EXPECT_EQ(compared, kFrames);
    ASSERT_EQ(queued.size(), kFrames);
    EXPECT_EQ(counters.queued, queued.size());
    ASSERT_EQ(rig.completions.size(), kFrames);
    for (std::size_t i = 0; i < queued.size(); ++i) {
        const auto& picture = queued[i].picture;
        EXPECT_EQ(picture.frame, i + 1);
        EXPECT_EQ(picture.stream_id, rig.completions[i].session_ns);
        EXPECT_EQ(std::optional<std::uint64_t>{picture.capture_generation}, rig.completions[i].capture_generation);
        EXPECT_GE(queued[i].drawn_ns, picture.decoded_ns);
        EXPECT_GE(queued[i].observed_ns, queued[i].drawn_ns);
        EXPECT_EQ(rig.lines_with("video_fence_seen", "\"frame\":" + std::to_string(i + 1) + ","), 1U) << i + 1;
    }
    // §16 gate 1: the whole frame and both edge strips.
    EXPECT_GE(psnr_min, 50.0);
    EXPECT_GE(bottom_min, 50.0);
    EXPECT_GE(right_min, 50.0);
    EXPECT_EQ(counters.import_failures, 0U);
    EXPECT_EQ(counters.quarantined, 0U);
    EXPECT_GT(counters.fences, 0U);
    EXPECT_EQ(counters.images_created, counters.images_destroyed);
    rig.window.close();
}

// #355: scaled, the cropped pane's last column takes no colour from a
// contrasting margin. The clip is a solid blue picture with a 4 px red right
// margin, so chroma texels 638 and 639 are wholly margin. Without the
// crop-aware clamp a bilinear chroma tap at the last pane column would weight
// texel 638 by about a quarter, pulling red up by tens of levels.
TEST(ZeroCopyQuickHardware, AScaledCropTakesNoChromaFromTheMargin) {
    if (!hardware_requested()) {
        GTEST_SKIP() << "set AA_GPU_HW_TESTS=1 on the Jetson";
    }
    constexpr unsigned kFrames = 4;
    constexpr unsigned kContent = kWidth - 4;
    std::shared_ptr<const gpu::hardware::Clip> edge = gpu::hardware::clip(
        protocol::VideoCodec::h264, kWidth, kHeight, kFrames, 'a', "solid-color foreground-color=0xff2040c0",
        "video/x-raw,format=I420,width=1276,height=720 ! videobox right=-4 fill=red");
    ASSERT_NE(edge, nullptr) << "gst-launch could not make the edge clip";
    Rig rig;
    rig.start(kFrames, edge);
    ASSERT_FALSE(HasFatalFailure());
    // Scaled down (linear filtering), the pane shows columns 0..1275 only.
    constexpr int kDrawnWidth = 957;
    constexpr int kDrawnHeight = 540;
    rig.item->setSize(QSizeF(kDrawnWidth, kDrawnHeight));
    rig.item->set_source_crop(QRectF(0, 0, static_cast<double>(kContent) / kWidth, 1));
    for (std::size_t i = 0; i < kFrames; ++i) {
        ASSERT_TRUE(rig.step(i)) << i;
    }
    static_cast<void>(events_until([] { return false; }, 50ms));
    const auto pixels = rgba_of(rig.window.grabWindow());
    const auto expected = gpu_probe::i420_to_rgba(rig.fixture->references[kFrames - 1].data(), kWidth, kHeight,
                                                  gpu_probe::Matrix::bt709);
    // Mean colour of a column over the middle rows (away from the corners).
    const auto mean = [](const std::vector<std::uint8_t>& rgba, unsigned stride, unsigned column, unsigned rows,
                         unsigned channel) {
        double sum = 0;
        for (unsigned row = rows / 4; row < rows * 3 / 4; ++row) {
            sum += rgba[(static_cast<std::size_t>(row) * stride + column) * 4 + channel];
        }
        return sum / (rows / 2);
    };
    for (unsigned channel = 0; channel < 3; ++channel) {
        const double drawn = mean(pixels, kWidth, kDrawnWidth - 1, kDrawnHeight, channel);
        const double inside = mean(pixels, kWidth, kDrawnWidth / 2, kDrawnHeight, channel);
        const double reference = mean(expected, kWidth, kContent - 1, kHeight, channel);
        std::cout << "[hw] edge channel " << channel << " last " << drawn << " middle " << inside << " reference "
                  << reference << std::endl;
        EXPECT_NEAR(drawn, reference, 6.0) << "channel " << channel;
        EXPECT_NEAR(drawn, inside, 6.0) << "channel " << channel;
    }
    rig.session->close();
    rig.item->clear_upload();
    EXPECT_TRUE(rig.retired(3s));
    for (const auto& fault : rig.faults) {
        ADD_FAILURE() << "render fault " << fault;
    }
    rig.window.close();
}

// §9: a stop (here as on a disconnect) while the window cannot render. Qt
// discards render jobs then; the lease and imports must still go in time.
TEST(ZeroCopyQuickHardware, AStopWhileMinimizedReleasesWithoutARestart) {
    if (!hardware_requested()) {
        GTEST_SKIP() << "set AA_GPU_HW_TESTS=1 on the Jetson";
    }
    Rig rig;
    rig.start(10);
    ASSERT_FALSE(HasFatalFailure());
    for (std::size_t i = 0; i < 6; ++i) {
        ASSERT_TRUE(rig.step(i)) << i;
    }
    rig.window.showMinimized();
    ASSERT_TRUE(events_until([&] { return !rig.window.isExposed(); })) << "the window manager kept it exposed";
    static_cast<void>(events_until([] { return false; }, 100ms));
    rig.session->close();
    EXPECT_TRUE(rig.retired(3s));
    const auto counters = rig.scene->presenter().counters();
    std::cout << "[hw] minimized stop: images " << counters.images_created << "/" << counters.images_destroyed
              << " quarantined " << counters.quarantined << " pool_reclaimed "
              << rig.lines_with("gpu_pool_reclaimed", "capture_generation") << std::endl;
    EXPECT_FALSE(gpu::GpuPathState::process()->restart_required());
    EXPECT_EQ(rig.lines_with("gpu_pool_reclaimed", "capture_generation"), 1U);
    EXPECT_EQ(counters.images_created, counters.images_destroyed);
    EXPECT_EQ(counters.quarantined, 0U);
    for (const auto& fault : rig.faults) {
        ADD_FAILURE() << "render fault " << fault;
    }
    // The window renders again afterwards.
    rig.window.showNormal();
    EXPECT_TRUE(events_until([&] { return rig.window.isExposed(); }));
    rig.window.close();
}

} // namespace
} // namespace aa::display::quick_video

int main(int argc, char** argv) {
    // Route A needs EGL on X11 and an OpenGL ES context (docs/gpu-video.md §10).
    qputenv("QT_XCB_GL_INTEGRATION", "xcb_egl");
    qputenv("QSG_RHI_BACKEND", "opengl");
    qputenv("QT_SCALE_FACTOR", "1");
    QSurfaceFormat format = QSurfaceFormat::defaultFormat();
    format.setRenderableType(QSurfaceFormat::OpenGLES);
    QSurfaceFormat::setDefaultFormat(format);
    testing::InitGoogleTest(&argc, argv);
    if (std::getenv("AA_GPU_HW_TESTS") == nullptr) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QGuiApplication app(argc, argv);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    return RUN_ALL_TESTS();
}
