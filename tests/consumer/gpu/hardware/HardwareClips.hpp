// SPDX-License-Identifier: GPL-3.0-or-later
// Jetson hardware test fixtures: software-encoded clips and their software
// decode (GStreamer x264/x265 and avdec), generated into TMPDIR.
#pragma once

#include <aa/protocol/Protocol.hpp>

#include "probe_core.hpp"

#include <cstdlib>
#include <functional>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace aa::consumer::gpu::hardware {

struct Clip {
    std::vector<std::vector<std::uint8_t>> units;
    // I420, display order. Converted to RGBA only for the frame compared: whole
    // RGBA clips of every class would take gigabytes of the Jetson's memory.
    std::vector<std::vector<std::uint8_t>> references;
};

inline bool shell(const std::string& command) {
    const int status = std::system((command + " >/dev/null 2>&1").c_str());
    return status == 0;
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
    const std::string source = "gst-launch-1.0 -q videotestsrc num-buffers=" + std::to_string(frames)
        + " pattern=" + pattern + " horizontal-speed=4 ! "
        + (filter.empty() ? std::string{} : std::string{filter} + " ! ") + "video/x-raw,format=I420,width=" + std::to_string(width)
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
inline std::unique_ptr<Clip> clip_from_file(const std::string& path, unsigned width, unsigned height) {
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

} // namespace aa::consumer::gpu::hardware
