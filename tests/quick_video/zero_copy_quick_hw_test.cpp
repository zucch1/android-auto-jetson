// SPDX-License-Identifier: GPL-3.0-or-later
// Jetson hardware test of route A in the Qt Quick item (#85 PR 4b-2): the real
// decoder and EGL import behind the display's decode sessions, drawn by the
// zero-copy node in a window and grabbed back, compared with a software decode.
// Skips unless AA_GPU_HW_TESTS=1 and AA_GPU_QUALIFICATION_ALLOWLIST names an
// allowlist file (aa_gpu_hw_test writes one). Opens a 1280x720 window on DISPLAY.
// The aa:: headers first: Qt's `signals` keyword macro would rewrite them.
#include "ZeroCopyDisplay.hpp"
#include "qt_adapter/VideoItem.hpp"

#include "HardwareClips.hpp"

#include <aa/consumer/gpu/ZeroCopyPicture.hpp>

#include <gtest/gtest.h>

#include <QGuiApplication>
#include <QQuickWindow>
#include <QSurfaceFormat>

#include <chrono>
#include <cstdlib>
#include <iostream>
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

TEST(ZeroCopyQuickHardware, TheItemPaintsTheDecodersAllocationPixelExactly) {
    const char* enabled = std::getenv("AA_GPU_HW_TESTS");
    const char* allowlist = std::getenv("AA_GPU_QUALIFICATION_ALLOWLIST");
    if (enabled == nullptr || std::string_view{enabled} != "1" || allowlist == nullptr) {
        GTEST_SKIP() << "set AA_GPU_HW_TESTS=1 and AA_GPU_QUALIFICATION_ALLOWLIST on the Jetson";
    }
    constexpr unsigned kWidth = 1280;
    constexpr unsigned kHeight = 720;
    const protocol::VideoProfile profile{kWidth, kHeight, 30};
    auto prepared = zero_copy::prepare(std::string{allowlist}, std::span{&profile, 1});
    ASSERT_TRUE(std::holds_alternative<zero_copy::Setup>(prepared))
        << std::get<zero_copy::SetupFailure>(prepared).message;
    auto& setup = std::get<zero_copy::Setup>(prepared);
    const auto fixture = gpu::hardware::clip(protocol::VideoCodec::h264, kWidth, kHeight, 60);
    ASSERT_NE(fixture, nullptr);

    std::mutex mutex;
    std::vector<gpu_import::PresenterEvent> events;
    std::vector<std::string> faults;
    std::vector<std::string> lines;
    QQuickWindow window;
    window.setColor(Qt::black);
    window.resize(kWidth, kHeight);
    auto* item = new VideoItem(window.contentItem());
    item->setSize(QSizeF(kWidth, kHeight));
    item->enable_zero_copy(
        [&](const gpu_import::PresenterEvent& event) {
            const std::lock_guard lock{mutex};
            events.push_back(event);
        },
        [&](std::string_view cause) {
            const std::lock_guard lock{mutex};
            faults.emplace_back(cause);
        });
    window.show();
    ASSERT_TRUE(events_until([&] { return window.isExposed() && window.isSceneGraphInitialized(); }));

    const auto scene = item->zero_copy_scene();
    zero_copy::SessionHooks hooks;
    hooks.on_event = [&](std::string line) {
        const std::lock_guard lock{mutex};
        lines.push_back(std::move(line));
    };
    hooks.on_detach = [scene](std::uint64_t generation) { scene->presenter().detach(generation); };
    consumer::DecodeConfig config;
    config.caps = profile;
    std::uint64_t latest = 0;
    config.on_frame = [&](const consumer::DecodedFrame& frame) {
        latest = frame.frame;
        item->publish(frame);
    };
    auto opened = zero_copy::decode_sessions(setup.runtime, hooks)(config);
    ASSERT_TRUE(opened.has_value());
    auto session = std::move(opened.value());

    double psnr_min = 1e9;
    unsigned compared = 0;
    const auto submit = [&](std::size_t index) {
        ipc::VideoAccessUnit unit;
        unit.frame = index + 1;
        unit.sequence = index + 1;
        unit.timestamp_ns = (index + 1) * 33'000'000;
        unit.payload = fixture->units[index];
        return session->submit(unit).has_value();
    };
    // Each picture comes out once the next AU is queued (the decoder holds one).
    for (std::size_t i = 0; i < fixture->units.size(); ++i) {
        ASSERT_TRUE(submit(i)) << i;
        if (i == 0) {
            continue;
        }
        ASSERT_TRUE(events_until([&] {
            static_cast<void>(session->pump(core::Milliseconds{2}));
            return latest == i;
        })) << i << (session->report().worker_fault ? " worker fault" : "");
        const QImage grabbed = window.grabWindow();
        ASSERT_EQ(grabbed.size(), QSize(kWidth, kHeight));
        const auto expected =
            gpu_probe::i420_to_rgba(fixture->references[i - 1].data(), kWidth, kHeight, gpu_probe::Matrix::bt709);
        const double psnr =
            gpu_probe::psnr_rgba(rgba_of(grabbed), expected, kWidth, kHeight, 0, 0, kWidth, kHeight);
        psnr_min = std::min(psnr_min, psnr);
        ++compared;
        static_cast<void>(events_until([] { return false; }, 20ms)); // real swaps and fences
    }
    ASSERT_TRUE(session->end_of_stream().has_value());
    ASSERT_TRUE(events_until([&] {
        static_cast<void>(session->pump(core::Milliseconds{2}));
        return latest == fixture->units.size();
    }));
    static_cast<void>(events_until([] { return false; }, 200ms));
    session->close();
    item->clear_upload();
    static_cast<void>(events_until([] { return false; }, 300ms));
    EXPECT_EQ(setup.runtime.state ? setup.runtime.state->join_retired(2s) : gpu::GpuPathState::process()->join_retired(2s),
              0U);
    EXPECT_FALSE(gpu::GpuPathState::process()->restart_required());
    const auto counters = scene->presenter().counters();
    unsigned queued = 0;
    for (const auto& event : events) {
        queued += event.stage == gpu_import::PresenterEvent::Stage::queued ? 1U : 0U;
    }
    std::cout << "[hw] quick: compared " << compared << " psnr_min " << psnr_min << " published " << counters.published
              << " queued " << queued << " fences " << counters.fences << " finish_proofs " << counters.finish_proofs
              << " images " << counters.images_created << "/" << counters.images_destroyed << " import_failures "
              << counters.import_failures << " quarantined " << counters.quarantined << std::endl;
    for (const auto& line : lines) {
        std::cout << "[hw] " << line << '\n';
    }
    for (const auto& fault : faults) {
        ADD_FAILURE() << "render fault " << fault;
    }
    EXPECT_GE(psnr_min, 50.0); // §16 gate 1
    EXPECT_EQ(counters.import_failures, 0U);
    EXPECT_EQ(counters.quarantined, 0U);
    EXPECT_GT(counters.fences, 0U);
    EXPECT_EQ(counters.images_created, counters.images_destroyed);
    window.close();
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
