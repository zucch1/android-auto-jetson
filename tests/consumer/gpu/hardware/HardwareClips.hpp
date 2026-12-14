// SPDX-License-Identifier: GPL-3.0-or-later
// Jetson hardware test fixtures: software-encoded clips and their software
// decode (GStreamer x264/x265 and avdec), generated into TMPDIR.
#pragma once

#include <aa/protocol/Protocol.hpp>

#include "probe_core.hpp"

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace aa::consumer::gpu::hardware {

struct Clip {
    std::vector<std::vector<std::uint8_t>> units;
    // I420, display order. Converted to RGBA only for the frame compared: whole
    // RGBA clips of every class would take gigabytes of the Jetson's memory.
    std::vector<std::vector<std::uint8_t>> references;
};

inline void append_tokens(std::vector<std::string>& out, std::string_view text) {
    std::size_t pos = 0;
    while (pos < text.size()) {
        while (pos < text.size() && text[pos] == ' ') {
            ++pos;
        }
        const std::size_t start = pos;
        while (pos < text.size() && text[pos] != ' ') {
            ++pos;
        }
        if (pos > start) {
            out.emplace_back(text.substr(start, pos - start));
        }
    }
}

struct ScopedFd {
    int fd = -1;
    ScopedFd() = default;
    explicit ScopedFd(int value) : fd(value) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& other) noexcept : fd(other.fd) { other.fd = -1; }
    ScopedFd& operator=(ScopedFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
    void reset() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
    explicit operator bool() const { return fd >= 0; }
};

inline ScopedFd open_for_child(const std::filesystem::path& path, int flags, mode_t mode = 0) {
    int fd = ::open(path.c_str(), flags | O_CLOEXEC, mode);
    if (fd < 0) {
        return {};
    }
    // Keep the parent's descriptor above the child's target slots (3 and 4)
    // so posix_spawn_file_actions_adddup2() always duplicates onto a distinct
    // descriptor (clearing FD_CLOEXEC in the child) while this parent fd stays
    // FD_CLOEXEC and closes automatically on exec.
    if (fd <= 4) {
        const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, 5);
        ::close(fd);
        fd = moved;
    }
    return ScopedFd{fd};
}

inline bool run_gst_launch(const std::vector<std::string>& args, int input_fd, int output_fd) {
    std::string program = "gst-launch-1.0";
    std::vector<std::string> owned = args;
    std::vector<char*> argv;
    argv.reserve(owned.size() + 2);
    argv.push_back(program.data());
    for (auto& arg : owned) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        return false;
    }
    bool actions_ok =
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) == 0
        && posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) == 0;
    if (actions_ok && input_fd >= 0) {
        actions_ok = posix_spawn_file_actions_adddup2(&actions, input_fd, 3) == 0;
    }
    if (actions_ok && output_fd >= 0) {
        actions_ok = posix_spawn_file_actions_adddup2(&actions, output_fd, 4) == 0;
    }
    pid_t pid = -1;
    const int spawned = actions_ok
        ? posix_spawnp(&pid, program.c_str(), &actions, nullptr, argv.data(), environ)
        : -1;
    posix_spawn_file_actions_destroy(&actions);
    if (spawned != 0) {
        return false;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return false;
        }
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

inline std::vector<std::uint8_t> read(const std::filesystem::path& path) {
    std::ifstream stream{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
}

// A software-encoded clip and its software decode. Variant 'a' and 'b' have
// the same size and different parameter sets (the probe's choices).
// `filter`, when set, is a gst-launch fragment placed after the source (it
// must end in raw video the caps below accept), e.g. to pad a margin.
inline std::unique_ptr<Clip> clip(protocol::VideoCodec codec, unsigned width, unsigned height, unsigned frames, char variant = 'a',
                           const char* pattern = "smpte", std::string_view filter = {}) {
    const std::string name = std::string{codec == protocol::VideoCodec::h264 ? "h264" : "h265"} + "-" + std::to_string(width)
        + "x" + std::to_string(height) + "-" + std::to_string(frames) + variant
        + std::to_string(std::hash<std::string_view>{}(pattern))
        + (filter.empty() ? std::string{} : "-" + std::to_string(std::hash<std::string_view>{}(filter)));
    const char* tmp = std::getenv("TMPDIR");
    const std::filesystem::path directory = std::filesystem::path{tmp != nullptr ? tmp : "/tmp"} / "aa-gpu-hw";
    std::filesystem::create_directories(directory);
    const auto stream = directory / (name + (codec == protocol::VideoCodec::h264 ? ".h264" : ".h265"));
    const auto raw = directory / (name + ".i420");
    const bool h264 = codec == protocol::VideoCodec::h264;
    const std::string encoder = h264
        ? std::string{"x264enc pass=quant speed-preset=ultrafast tune=zerolatency bframes=0 key-int-max=60 quantizer="}
            + (variant == 'a' ? "22 ! video/x-h264,profile=main" : "34 ! video/x-h264,profile=high") + " ! h264parse"
        : std::string{"x265enc speed-preset=ultrafast tune=zerolatency key-int-max=60 option-string=bframes=0:"}
            + (variant == 'a' ? "qp=22" : "qp=34:sao=0:cbqpoffs=2") + " ! h265parse";
    const std::string caps = std::string{"video/x-"} + (h264 ? "h264" : "h265") + ",stream-format=byte-stream,alignment=au";
    std::vector<std::string> source = {
        "-q",
        "videotestsrc",
        "num-buffers=" + std::to_string(frames),
    };
    {
        std::vector<std::string> pattern_tokens;
        append_tokens(pattern_tokens, pattern);
        if (!pattern_tokens.empty()) {
            source.push_back("pattern=" + pattern_tokens.front());
            for (std::size_t i = 1; i < pattern_tokens.size(); ++i) {
                source.push_back(pattern_tokens[i]);
            }
        }
    }
    source.push_back("horizontal-speed=4");
    source.push_back("!");
    if (!filter.empty()) {
        append_tokens(source, filter);
        source.push_back("!");
    }
    source.push_back("video/x-raw,format=I420,width=" + std::to_string(width)
                     + ",height=" + std::to_string(height) + ",framerate=30/1,colorimetry=bt709");
    source.push_back("!");
    append_tokens(source, encoder);
    source.push_back("!");
    source.push_back(caps);
    source.push_back("!");
    source.push_back("fdsink");
    source.push_back("fd=4");

    const std::vector<std::string> decode = {
        "-q",
        "fdsrc",
        "fd=3",
        "!",
        h264 ? "h264parse" : "h265parse",
        "!",
        h264 ? "avdec_h264" : "avdec_h265",
        "!",
        "videoconvert",
        "!",
        "video/x-raw,format=I420",
        "!",
        "fdsink",
        "fd=4",
    };
    auto cleanup = [&] {
        std::error_code ec;
        std::filesystem::remove(stream, ec);
        std::filesystem::remove(raw, ec);
    };
    {
        ScopedFd stream_out = open_for_child(stream, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (!stream_out || !run_gst_launch(source, -1, stream_out.fd)) {
            cleanup();
            return nullptr;
        }
    }
    {
        ScopedFd stream_in = open_for_child(stream, O_RDONLY);
        ScopedFd raw_out = open_for_child(raw, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (!stream_in || !raw_out || !run_gst_launch(decode, stream_in.fd, raw_out.fd)) {
            cleanup();
            return nullptr;
        }
    }
    const auto bytes = read(stream);
    const auto reference = read(raw);
    cleanup();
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
inline std::unique_ptr<Clip> clip_from_file(const std::string& path, unsigned width, unsigned height) {
    const char* tmp = std::getenv("TMPDIR");
    const std::filesystem::path directory = std::filesystem::path{tmp != nullptr ? tmp : "/tmp"} / "aa-gpu-hw";
    std::filesystem::create_directories(directory);
    const auto raw = directory / "fixture.i420";
    const std::vector<std::string> decode = {
        "-q",
        "fdsrc",
        "fd=3",
        "!",
        "h264parse",
        "!",
        "avdec_h264",
        "!",
        "videoconvert",
        "!",
        "video/x-raw,format=I420",
        "!",
        "fdsink",
        "fd=4",
    };
    {
        ScopedFd fixture_in = open_for_child(path, O_RDONLY);
        ScopedFd raw_out = open_for_child(raw, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (!fixture_in || !raw_out || !run_gst_launch(decode, fixture_in.fd, raw_out.fd)) {
            std::error_code ec;
            std::filesystem::remove(raw, ec);
            return nullptr;
        }
    }
    const auto bytes = read(path);
    const auto reference = read(raw);
    std::error_code ec;
    std::filesystem::remove(raw, ec);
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

} // namespace aa::consumer::gpu::hardware
