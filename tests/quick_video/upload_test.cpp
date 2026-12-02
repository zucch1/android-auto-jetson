// SPDX-License-Identifier: GPL-3.0-or-later
#include "LatestUse.hpp"
#include "UploadColour.hpp"
#include "qt_adapter/VideoItem.hpp"

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QQuickWindow>
#include <QScreen>
#include <QThread>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>

namespace aa::display::quick_video {
namespace {

TEST(UploadPolicy, LatestPassMustBeCoveredBeforeTextureReuse) {
    enum class Fence { pending, covered, errored };
    LatestUse<std::shared_ptr<Fence>> texture;
    const auto signalled = [](const auto& fence) { return *fence == Fence::covered; };
    EXPECT_TRUE(texture.reusable(signalled));
    texture.begin();
    EXPECT_FALSE(texture.reusable(signalled));
    const auto first = std::make_shared<Fence>(Fence::pending);
    texture.cover(first);
    EXPECT_FALSE(texture.reusable(signalled));
    *first = Fence::covered;
    EXPECT_TRUE(texture.reusable(signalled));
    texture.begin(); // Redraw invalidates the earlier signalled fence.
    EXPECT_FALSE(texture.reusable(signalled));
    texture.cover({});
    EXPECT_FALSE(texture.reusable(signalled));
    const auto last = std::make_shared<Fence>(Fence::errored);
    texture.cover(last);
    EXPECT_FALSE(texture.reusable(signalled));
    *last = Fence::covered;
    EXPECT_TRUE(texture.reusable(signalled));
}

TEST(UploadPolicy, MatrixAndRangeConstants) {
    using consumer::YuvMatrix;
    using consumer::YuvRange;
    const auto sd = upload_transform(YuvMatrix::bt601, YuvRange::full, 720);
    EXPECT_FLOAT_EQ(sd.offset[0], 0.0F);
    EXPECT_FLOAT_EQ(sd.offset[1], 128.0F / 255.0F);
    EXPECT_FLOAT_EQ(sd.red[0], 1.0F);
    EXPECT_NEAR(sd.red[2], 1.402F, 0.00001F);
    EXPECT_NEAR(sd.green[1], -0.344136F, 0.00001F);
    EXPECT_NEAR(sd.green[2], -0.714136F, 0.00001F);
    EXPECT_NEAR(sd.blue[1], 1.772F, 0.00001F);
    const auto hd = upload_transform(YuvMatrix::bt709, YuvRange::limited, 480);
    EXPECT_FLOAT_EQ(hd.offset[0], 16.0F / 255.0F);
    EXPECT_FLOAT_EQ(hd.red[0], 255.0F / 219.0F);
    EXPECT_NEAR(hd.red[2], 1.792741F, 0.00001F);
    EXPECT_NEAR(hd.green[1], -0.213249F, 0.00001F);
    EXPECT_NEAR(hd.green[2], -0.532909F, 0.00001F);
    EXPECT_NEAR(hd.blue[1], 2.112402F, 0.00001F);
    EXPECT_EQ(upload_transform(YuvMatrix::unspecified, YuvRange::unspecified, 720).red, hd.red);
    EXPECT_EQ(upload_transform(YuvMatrix::unspecified, YuvRange::full, 719).blue, sd.blue);
}

TEST(UploadPixels, SharedVideoItemDrawsPaddedPlanesWithCorrectOrientation) {
    std::atomic<std::uint64_t> queued{0};
    std::atomic<unsigned> uploads{0};
    std::atomic<bool> faulted{false};
    QQuickWindow window;
    window.setGeometry(0, 0, 4, 4);
    VideoItem item(window.contentItem());
    item.setSize(QSizeF(4, 4));
    item.enable_upload([&](const UploadEvent& event) {
        if (event.stage == UploadEvent::Stage::queued) {
            uploads = event.gl_uploads;
            ++queued;
        } else if (event.stage == UploadEvent::Stage::fault) {
            ADD_FAILURE() << event.reason;
            faulted = true;
        }
    });
    window.show();
    QElapsedTimer timeout;
    timeout.start();
    while (!window.isExposed() && timeout.elapsed() < 3000) {
        QGuiApplication::processEvents();
        QThread::msleep(5);
    }
    ASSERT_TRUE(window.isExposed());
    ASSERT_EQ(window.rendererInterface()->graphicsApi(), QSGRendererInterface::OpenGL);
    auto pixels = std::make_shared<consumer::UploadFrame>();
    pixels->matrix = consumer::YuvMatrix::bt709;
    pixels->range = consumer::YuvRange::limited;
    pixels->planes = {{{1, 7}, {31, 5}, {45, 3}}};
    pixels->bytes.resize(52, 222);
    const std::array<std::uint8_t, 4> first{16, 235, 81, 81};
    const std::array<std::uint8_t, 4> last{126, 64, 16, 235};
    for (std::size_t row = 0; row < 4; ++row) {
        const auto& values = row < 2 ? first : last;
        std::copy(values.begin(), values.end(), pixels->bytes.data() + 1 + row * 7);
    }
    pixels->bytes[31] = 128; pixels->bytes[32] = 90;
    pixels->bytes[36] = 128; pixels->bytes[37] = 128;
    pixels->bytes[45] = 128; pixels->bytes[46] = 240;
    pixels->bytes[48] = 128; pixels->bytes[49] = 128;
    consumer::DecodedFrame frame;
    frame.width = 4;
    frame.height = 4;
    frame.upload = pixels;
    item.publish(frame);
    timeout.restart();
    while (!queued.load() && !faulted.load() && timeout.elapsed() < 3000) {
        QGuiApplication::processEvents();
        QThread::msleep(5);
    }
    ASSERT_FALSE(faulted.load());
    ASSERT_EQ(queued.load(), 1U);
    EXPECT_EQ(uploads.load(), 3U);
    const auto image = window.screen()->grabWindow(window.winId()).toImage();
    ASSERT_EQ(image.size(), QSize(4, 4));
    EXPECT_EQ(image.pixel(0, 0), qRgb(0, 0, 0));
    EXPECT_EQ(image.pixel(1, 0), qRgb(255, 255, 255));
    EXPECT_EQ(image.pixel(2, 0), qRgb(255, 24, 0));
    EXPECT_EQ(image.pixel(0, 3), qRgb(128, 128, 128));
    EXPECT_EQ(image.pixel(1, 3), qRgb(56, 56, 56));
    EXPECT_EQ(image.pixel(3, 3), qRgb(255, 255, 255));
    EXPECT_EQ(queued.load(), 1U);
}

} // namespace
} // namespace aa::display::quick_video
