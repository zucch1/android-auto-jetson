// SPDX-License-Identifier: GPL-3.0-or-later
// Host self-test of the probe's pure helpers (ctest consumer_gpu_layout_probe_selftest).
#include "mock_decoder.hpp"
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
    {
        // Review P2-8: the H.265 code comes from what the decoder offers.
        const auto h264 = fourcc_of('H', '2', '6', '4');
        const auto hevc = fourcc_of('H', 'E', 'V', 'C');
        const auto h265 = fourcc_of('H', '2', '6', '5');
        expect(choose_coded_format(Codec::h265, {h264, hevc, h265}) == hevc, "HEVC preferred when offered");
        expect(choose_coded_format(Codec::h265, {h264, h265}) == h265, "H265 taken when it is all that is offered");
        expect(!choose_coded_format(Codec::h265, {h264}), "no H.265 code offered: nothing requested");
        expect(choose_coded_format(Codec::h264, {hevc, h264}) == h264, "H264");
    }
    {
        // Review P2-7: 60 imports with 1 comparison is not a pixel pass.
        PixelEvidence evidence{60, 60, 1, 59.0, 58.0};
        expect(!pixel_pass(evidence, 60, 50.0), "missing comparisons fail");
        evidence.compared = 60;
        expect(pixel_pass(evidence, 60, 50.0), "full evidence passes");
        expect(!pixel_pass(evidence, 61, 50.0), "fewer attempts than required fail");
        expect(!pixel_pass(PixelEvidence{}, 0, 50.0), "no requirement is no pass");
        evidence.imported = 59;
        expect(!pixel_pass(evidence, 60, 50.0), "an import failure fails");
        evidence = PixelEvidence{3, 3, 3, 59.0, 49.9};
        expect(!pixel_pass(evidence, 3, 50.0), "edge strip below threshold fails");
    }
    {
        // Bot P2: a truncated decode with perfect pixels is incomplete
        // evidence, not a pass. (The old gate shrank `required` to the 20
        // pictures that arrived, which passed.)
        const PixelEvidence truncated{20, 20, 20, 59.3, 58.9};
        expect(pixel_pass(truncated, 20, 50.0), "the shrunken gate would have passed it");
        const CandidateVerdict verdict = judge(truncated, 60, 50.0);
        expect(!verdict.evidence_complete, "20 of 60 frames is incomplete evidence");
        expect(!verdict.pixel_pass, "incomplete evidence is no pass");
        const CandidateVerdict full = judge(PixelEvidence{60, 60, 60, 59.3, 58.9}, 60, 50.0);
        expect(full.evidence_complete && full.pixel_pass, "complete evidence passes");

        RestartEvidence restart{true, Completion::last_flag, true, false, 0, true, false, 60, 60, true};
        expect(restart_evidence_pass(restart), "complete restart evidence passes");
        auto broken = restart;
        broken.pictures = 20; // truncated, pixels otherwise perfect
        expect(!restart_evidence_pass(broken), "truncated restart decode fails");
        broken = restart;
        broken.timed_out = true;
        expect(!restart_evidence_pass(broken), "timed-out drain fails");
        broken = restart;
        broken.completion = Completion::none;
        expect(!restart_evidence_pass(broken), "an unfinished drain fails");
        broken = restart;
        broken.outputs_back = false;
        expect(!restart_evidence_pass(broken), "OUTPUT buffers outstanding fails");
        broken = restart;
        broken.source_changes_after_restart = 1;
        expect(!restart_evidence_pass(broken), "SOURCE_CHANGE after restart fails");
        broken = restart;
        broken.identities_match = false;
        expect(!restart_evidence_pass(broken), "changed per-index identities fail");
        broken = restart;
        broken.output_from_unrecorded_buffer = true;
        expect(!restart_evidence_pass(broken), "output from an unrecorded buffer fails");
        broken = restart;
        broken.any_pixel_pass = false;
        expect(!restart_evidence_pass(broken), "no pixel pass fails");
    }
    {
        // Review P2-7: swapped allocations keep the inode set, not the map.
        const IdentityMap before{{0, {10, 4096}}, {1, {11, 4096}}};
        IdentityMap swapped{{0, {11, 4096}}, {1, {10, 4096}}};
        expect(same_identities(before, before), "unchanged identities match");
        expect(!same_identities(before, swapped), "swapped indices differ");
        expect(!same_identities({}, {}), "nothing observed is no match");
    }
    {
        // One picture is expected per access unit that carries one: trailing
        // non-VCL NAL units open a unit that expects none.
        auto data = h264_stream();
        expect(expected_pictures(split_access_units(data, Codec::h264)) == 3, "three pictures expected");
        data.insert(data.end(), {0, 0, 0, 1, 0x09, 0xf0});
        const auto units = split_access_units(data, Codec::h264);
        expect(units.size() == 4 && expected_pictures(units) == 3, "a trailing AUD expects no picture");
    }
    const auto mentions = [](const std::vector<std::string>& reasons, const char* text) {
        for (const auto& reason : reasons) {
            if (reason.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    };
    {
        // The first Jetson run: 69 pictures of a 70-AU clip, 60 requested, no
        // LAST, time limit. Enough pictures, incomplete drain: never "69 of 60
        // requested" as a shortfall.
        const DecodeEvidence run{70, 70, 70, 60, 69, 0, true, true, false, true, true, false, false};
        const DecodeVerdict verdict = assess_decode(run);
        expect(verdict.enough_pictures && !verdict.all_expected_pictures && verdict.completion == Completion::none,
               "69 pictures: enough, but one missing and no drain");
        expect(!mentions(verdict.incomplete, "fewer pictures than requested"), "69 >= 60 is no request shortfall");
        expect(mentions(verdict.incomplete, "pictures missing: 69 of 70 expected"), "the missing picture is named");
        expect(mentions(verdict.incomplete, "never returned V4L2_BUF_FLAG_LAST"), "the missing LAST is named");
        expect(mentions(verdict.incomplete, "time limit reached"), "the time limit is named");
        expect(verdict.failures.empty() && !verdict.complete(), "incomplete, not failed");
    }
    {
        const DecodeEvidence good{70, 70, 70, 60, 70, 0, true, true, true, true, false, false, false};
        expect(assess_decode(good).complete() && assess_decode(good).completion == Completion::last_flag
                   && assess_decode(good).notes.empty(),
               "all pictures, LAST and OUTPUT back is complete");
        // Measured on L4T R39.2.2: no LAST ever. All pictures, OUTPUT back and
        // the idle bound complete the decode, labelled.
        auto idle = good;
        idle.last_seen = false;
        idle.idle_ended = true;
        idle.eos_event = true;
        const DecodeVerdict without_last = assess_decode(idle);
        expect(without_last.complete() && without_last.completion == Completion::all_pictures_then_idle,
               "all pictures then idle completes without LAST");
        expect(mentions(without_last.notes, "WITHOUT V4L2_BUF_FLAG_LAST") && mentions(without_last.notes, "V4L2_EVENT_EOS arrived"),
               "the weaker basis is labelled");
        auto weaker = idle;
        weaker.pictures = 69;
        expect(completion_of(weaker) == Completion::none, "a missing picture is not completed by idling");
        weaker = idle;
        weaker.idle_ended = false;
        expect(completion_of(weaker) == Completion::none, "no idle bound, no completion without LAST");
        weaker = idle;
        weaker.outputs_back = false;
        expect(completion_of(weaker) == Completion::none, "an OUTPUT buffer outstanding blocks it");
        weaker = idle;
        weaker.timed_out = true;
        expect(completion_of(weaker) == Completion::none, "a time limit is never completion");
        weaker = idle;
        weaker.drain_accepted = false;
        expect(completion_of(weaker) == Completion::none, "no accepted drain request, no completion");
        auto changed = good;
        changed.requested = 90;
        auto verdict = assess_decode(changed);
        expect(mentions(verdict.incomplete, "fewer pictures than requested: 70 decoded, 90 requested"),
               "request shortfall named");
        expect(!mentions(verdict.incomplete, "drain incomplete"), "a complete drain is not blamed");
        changed = good;
        changed.outputs_back = false;
        verdict = assess_decode(changed);
        expect(mentions(verdict.incomplete, "OUTPUT buffers were still outstanding") && mentions(verdict.incomplete, "idle bound"),
               "outstanding OUTPUT buffers named");
        changed = good;
        changed.pictures = 69;
        expect(!assess_decode(changed).complete(), "LAST with a picture missing is incomplete");
        changed = good;
        changed.error_buffers = 1;
        expect(!assess_decode(changed).failures.empty(), "an ERROR buffer is a failure");
        changed = good;
        changed.pictures = 0;
        expect(!assess_decode(changed).failures.empty(), "no picture at all is a failure");
        changed = good;
        changed.pictures = 71;
        expect(!assess_decode(changed).failures.empty(), "more pictures than access units is a failure");
        changed = good;
        changed.drain_accepted = false;
        changed.last_seen = false;
        changed.idle_ended = true;
        expect(mentions(assess_decode(changed).failures, "refused every drain request"), "refused drain is a failure");
        expect(exit_code(false, false) == kExitComplete && exit_code(true, true) == kExitFailed
                   && exit_code(false, true) == kExitIncomplete,
               "exit codes: failure outranks incomplete");
    }
    {
        using Methods = std::vector<DrainMethod>;
        expect(parse_drains("auto") == Methods{DrainMethod::decoder_cmd_stop, DrainMethod::empty_output_buffer},
               "auto tries the decoder command first");
        expect(parse_drains("empty-output,cmd-stop")
                   == Methods{DrainMethod::empty_output_buffer, DrainMethod::decoder_cmd_stop},
               "an explicit order is kept");
        expect(!parse_drains("") && !parse_drains("cmd-stop,") && !parse_drains("eos"), "unknown drain names refused");
    }
    {
        expect(on_drain_idle(true, false, 0, 2) == IdleStep::next_method, "no LAST: try the next drain method");
        expect(on_drain_idle(true, false, 1, 2) == IdleStep::give_up, "no method left");
        expect(on_drain_idle(true, true, 0, 2) == IdleStep::give_up, "LAST seen: no second drain");
        expect(on_drain_idle(false, false, 0, 2) == IdleStep::give_up, "a drain that could not be sent ends the wait");
    }
    {
        RestartEvidence restart{true, Completion::none, true, false, 0, true, false, 59, 60, true};
        const auto reasons = restart_failures(restart);
        expect(reasons.size() == 2 && mentions(reasons, "did not complete") && mentions(reasons, "59 decoded, 60 requested"),
               "each unmet restart condition is named once");
    }
    {
        const std::uint8_t bytes[] = {'a'};
        expect(fnv1a64(bytes, 1) == 0xaf63dc4c8601ec8cULL, "FNV-1a 64 reference value");
        const auto record = [](std::uint64_t modifier, std::uint32_t pitch, std::vector<std::uint64_t> hashes,
                               unsigned attempts = 2) {
            return ImportRecord{true, modifier, pitch, attempts, std::move(hashes)};
        };
        // Modifiers 1 and 2 import bit-identically at both pitches; modifier 3
        // changes with the pitch; modifier 4 imports at one pitch only.
        const std::vector<ImportRecord> records{
            record(1, 1920, {7, 8}), record(1, 2048, {7, 8}), record(2, 1920, {7, 8}), record(2, 2048, {7, 8}),
            record(3, 1920, {7, 8}), record(3, 2048, {7, 9}), record(4, 1920, {5, 5}), record(4, 2048, {}),
        };
        const auto findings = pitch_findings(records);
        expect(findings.size() == 4, "one finding per modifier");
        if (findings.size() == 4) {
            expect(findings[0].effect == PitchEffect::ignored && findings[0].compared.size() == 2, "pitch ignored");
            expect(findings[1].effect == PitchEffect::ignored, "pitch ignored for the second modifier");
            expect(findings[2].effect == PitchEffect::changes_pixels, "pitch changes the pixels");
            expect(findings[3].effect == PitchEffect::untested && findings[3].failed == std::vector<std::uint32_t>{2048},
                   "one imported pitch proves nothing; the failed one is listed");
        }
        const auto classes = import_classes(records);
        expect(classes.size() == 8 && classes[0] == 0 && classes[1] == 0 && classes[2] == 0 && classes[3] == 0
                   && classes[4] == 0 && classes[5] == 1 && classes[6] == 2 && classes[7] == -1,
               "bit-identical candidates share one class; a failed import has none");
        expect(import_classes({record(1, 64, {7}, 2)})[0] == -1, "a missing frame is no class");
        // A modifier attribute that is absent is its own entry, not modifier 0.
        expect(pitch_findings({ImportRecord{false, 0, 64, 1, {1}}, ImportRecord{true, 0, 128, 1, {1}}}).size() == 2,
               "no-modifier and LINEAR (0) are distinct");
    }
    {
        // The whole run against the mock decoder as measured.
        mock::Scenario scenario;
        const RunReport report = scenario.run();
        expect(report.status == kExitComplete, "mock run: complete");
        expect(report.json.find("\"restart_pass\":true") != std::string::npos, "mock run: restart passes");
    }
    if (failures != 0) {
        std::fprintf(stderr, "%d self-test failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::puts("gpu-layout-probe self-test: PASS");
    return EXIT_SUCCESS;
}
