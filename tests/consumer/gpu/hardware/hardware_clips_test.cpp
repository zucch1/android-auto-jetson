// SPDX-License-Identifier: GPL-3.0-or-later
#include "HardwareClips.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

namespace aa::consumer::gpu::hardware {
namespace {

struct ScopedTmpDirEnv {
    std::filesystem::path cleanup_root;
    std::optional<std::string> previous;

    ScopedTmpDirEnv(const std::filesystem::path& root_to_remove, const std::filesystem::path& tmpdir)
        : cleanup_root(root_to_remove) {
        if (const char* old = std::getenv("TMPDIR"); old != nullptr) {
            previous = std::string{old};
        }
        std::filesystem::create_directories(tmpdir);
        ::setenv("TMPDIR", tmpdir.c_str(), 1);
    }

    ~ScopedTmpDirEnv() {
        if (previous.has_value()) {
            ::setenv("TMPDIR", previous->c_str(), 1);
        } else {
            ::unsetenv("TMPDIR");
        }
        std::error_code ec;
        std::filesystem::remove_all(cleanup_root, ec);
    }

    ScopedTmpDirEnv(const ScopedTmpDirEnv&) = delete;
    ScopedTmpDirEnv& operator=(const ScopedTmpDirEnv&) = delete;
};

bool has_software_h264_gstreamer() {
    return run_gst_launch(
        {
            "-q",
            "videotestsrc",
            "num-buffers=1",
            "!",
            "video/x-raw,format=I420,width=64,height=64",
            "!",
            "x264enc",
            "speed-preset=ultrafast",
            "tune=zerolatency",
            "!",
            "h264parse",
            "!",
            "avdec_h264",
            "!",
            "fakesink",
        },
        -1,
        -1);
}

TEST(HardwareClips, PathsWithQuotesBackslashesAndSpacesNeverEnterGStreamerGrammar) {
    if (!has_software_h264_gstreamer()) {
        GTEST_SKIP() << "gst-launch-1.0 with x264enc/avdec_h264 is not available";
    }

    const std::filesystem::path base = std::filesystem::temp_directory_path()
        / ("aa-hw-clips-test-" + std::to_string(::getpid()));
    const std::filesystem::path adversarial =
        base / R"(dir with spaces " ! identity name=injected ! identity name=" \ tail)";
    ScopedTmpDirEnv env{base, adversarial};

    // Exercise clip() with TMPDIR containing spaces, quotes, backslashes, and
    // GStreamer pipeline-injection syntax, plus a multi-token pattern & filter.
    constexpr unsigned kWidth = 128;
    constexpr unsigned kHeight = 96;
    constexpr unsigned kFrames = 2;
    const auto generated = clip(
        protocol::VideoCodec::h264,
        kWidth,
        kHeight,
        kFrames,
        'a',
        "solid-color foreground-color=0xff2040c0",
        "video/x-raw,format=I420,width=124,height=96 ! videobox right=-4 fill=red");
    ASSERT_NE(generated, nullptr);
    EXPECT_EQ(generated->units.size(), kFrames);
    EXPECT_EQ(generated->references.size(), kFrames);
    EXPECT_EQ(generated->references.front().size(), std::size_t{kWidth} * kHeight * 3 / 2);

    // Exercise clip_from_file() with a fixture located at an adversarial path.
    const std::filesystem::path fixture_copy =
        adversarial / R"(clip " ! identity name=injected ! identity name=" \ 720p.h264)";
    std::filesystem::copy_file(AA_GPU_TEST_FIXTURE_720P, fixture_copy,
                               std::filesystem::copy_options::overwrite_existing);
    const auto decoded = clip_from_file(fixture_copy.string(), 1280, 720);
    ASSERT_NE(decoded, nullptr);
    EXPECT_FALSE(decoded->units.empty());
    EXPECT_EQ(decoded->units.size(), decoded->references.size());
    EXPECT_EQ(decoded->references.front().size(), std::size_t{1280} * 720 * 3 / 2);
}

} // namespace
} // namespace aa::consumer::gpu::hardware
