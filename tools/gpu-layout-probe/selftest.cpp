// SPDX-License-Identifier: GPL-3.0-or-later
// Host self-test of the probe's pure helpers (ctest consumer_gpu_layout_probe_selftest).
#include "probe_core.hpp"

#include <cstdio>
#include <cstdlib>

using namespace aa::gpu_probe;

namespace {

int failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

std::vector<std::uint8_t> h264_stream() {
    // AUD SPS PPS IDR(first_mb=0) | slice(first_mb=0) | slice(first_mb=0) slice(first_mb!=0)
    return {0, 0, 0, 1, 0x09, 0xf0,                   // AUD
            0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1f,       // SPS
            0, 0, 0, 1, 0x68, 0xce, 0x38, 0x80,       // PPS
            0, 0, 1, 0x65, 0x88, 0x84, 0x00,          // IDR, first_mb_in_slice = 0
            0, 0, 0, 1, 0x41, 0x9a, 0x02,             // P, first_mb_in_slice = 0 -> new AU
            0, 0, 0, 1, 0x41, 0x9a, 0x04,             // P, new AU
            0, 0, 0, 1, 0x41, 0x5a, 0x06, 0x00, 0x00}; // P, first_mb != 0 -> same AU, trailing zeros
}

std::vector<std::uint8_t> h265_stream() {
    return {0, 0, 0, 1, 0x40, 0x01, 0x0c,       // VPS
            0, 0, 0, 1, 0x42, 0x01, 0x01,       // SPS
            0, 0, 0, 1, 0x44, 0x01, 0xc1,       // PPS
            0, 0, 0, 1, 0x26, 0x01, 0xaf,       // IDR_W_RADL, first_slice_segment_in_pic = 1
            0, 0, 0, 1, 0x02, 0x01, 0xd0,       // TRAIL_R first segment -> new AU
            0, 0, 0, 1, 0x02, 0x01, 0x50};      // TRAIL_R dependent segment -> same AU
}

} // namespace

int main() {
    {
        const auto data = h264_stream();
        const auto units = split_access_units(data, Codec::h264);
        expect(units.size() == 3, "h264: three access units");
        if (units.size() == 3) {
            expect(units[0].begin == 0, "h264: AU 0 starts at the AUD start code");
            expect(units[0].random_access, "h264: AU 0 is an IDR");
            expect(!units[1].random_access, "h264: AU 1 is not random access");
            expect(units[2].end == data.size() - 2, "h264: trailing zeros excluded");
            expect(data[units[1].begin + 4] == 0x41, "h264: AU 1 begins at its slice");
        }
    }
    {
        const auto data = h265_stream();
        const auto units = split_access_units(data, Codec::h265);
        expect(units.size() == 2, "h265: two access units");
        if (units.size() == 2) {
            expect(units[0].random_access, "h265: AU 0 is IRAP");
            expect(units[1].end == data.size(), "h265: dependent segment stays in AU 1");
        }
    }
    {
        const Rgb white = ycbcr_to_rgb(235, 128, 128, Matrix::bt709);
        const Rgb black = ycbcr_to_rgb(16, 128, 128, Matrix::bt709);
        expect(white.r == 255 && white.g == 255 && white.b == 255, "limited white");
        expect(black.r == 0 && black.g == 0 && black.b == 0, "limited black");
        // BT.709 red (R'=1): Y 63, Cb 102, Cr 240.
        const Rgb red = ycbcr_to_rgb(63, 102, 240, Matrix::bt709);
        expect(red.r >= 253 && red.g <= 2 && red.b <= 2, "bt709 red");
        const Rgb red601 = ycbcr_to_rgb(63, 102, 240, Matrix::bt601);
        expect(red601.r < 240, "bt601 differs from bt709 for the same code");
    }
    {
        // 4x2 I420 with a vertical gradient; flipping must lower PSNR.
        const std::vector<std::uint8_t> i420{16, 16, 16, 16, 235, 235, 235, 235, 128, 128, 128, 128};
        const auto rgba = i420_to_rgba(i420.data(), 4, 2, Matrix::bt709);
        expect(rgba.size() == 32, "rgba size");
        expect(std::isinf(psnr_rgba(rgba, rgba, 4, 2, 0, 0, 4, 2)), "identical is infinite PSNR");
        expect(psnr_rgba(rgba, rgba, 4, 2, 0, 0, 4, 2, true) < 10.0, "flipped compare scores low");
    }
    {
        const auto alignments = plane1_row_alignments(2211840, 1920, 1088);
        expect(alignments.size() == 1 && alignments[0] == 128, "E3: 1080p plane-1 offset is 1920 * align(1088, 128)");
        expect(parse_u64("0x0300000000606014") == 0x0300000000606014ULL, "hex modifier parses");
        expect(!parse_u64("0xzz"), "bad hex refused");
        expect(!parse_u64("99999999999999999999999"), "overflow refused");
        expect(hex64(0x0300000000606014ULL) == "0x0300000000606014", "hex64");
        expect(json_string("a\"b\n") == "\"a\\\"b\\n\"", "json escaping");
    }
    if (failures != 0) {
        std::fprintf(stderr, "%d self-test failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::puts("gpu-layout-probe self-test: PASS");
    return EXIT_SUCCESS;
}
