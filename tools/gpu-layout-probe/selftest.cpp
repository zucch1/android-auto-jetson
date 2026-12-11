// SPDX-License-Identifier: GPL-3.0-or-later
// Host self-test of the probe's pure helpers (ctest consumer_gpu_layout_probe_selftest).
#include "mock_decoder.hpp"
#include "probe_core.hpp"
#include "probe_fingerprint.hpp"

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

    }
    {
        // Review P2-7: swapped allocations keep the inode set, not the map.
        const IdentityMap before{{{0, 0}, {10, 4096}}, {{0, 1}, {10, 4096}}, {{1, 0}, {11, 4096}}};
        const IdentityMap swapped{{{0, 0}, {11, 4096}}, {{0, 1}, {10, 4096}}, {{1, 0}, {10, 4096}}};
        IdentityMap chroma = before;
        chroma[{0, 1}] = {12, 4096};
        expect(same_identities(before, before), "unchanged identities match");
        expect(!same_identities(before, swapped), "swapped indices differ");
        expect(!same_identities(before, chroma), "plane 1 alone moving differs");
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
        expect(i420_bytes(16, 16) == 384 && i420_bytes(3, 3) == 17, "I420 frame size, odd sizes rounded up");
    }
    const auto mentions = [](const std::vector<std::string>& reasons, const char* text) {
        for (const auto& reason : reasons) {
            if (reason.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    };
    // A 70-picture clip decoded completely and drained to LAST.
    const auto complete_decode = [] {
        DecodeEvidence evidence;
        evidence.aus_total = evidence.aus_queued = evidence.splitter_pictures = evidence.pictures = 70;
        evidence.generated_pictures = 70;
        evidence.reference_pictures = 70;
        evidence.requested = 60;
        for (std::uint64_t id = 1; id <= 70; ++id) {
            evidence.queued_ids.push_back(id);
        }
        evidence.returned_ids = evidence.queued_ids;
        evidence.capture_streamed = evidence.drain_issued = evidence.drain_accepted = true;
        evidence.last_seen = evidence.outputs_back = true;
        return evidence;
    };
    // The same without LAST, ended by the measured idle bound.
    const auto idle_decode = [&complete_decode] {
        DecodeEvidence evidence = complete_decode();
        evidence.last_seen = false;
        evidence.idle_ended = evidence.eos_event = true;
        evidence.quiet_ms = 3001;
        return evidence;
    };
    const auto lose_last_picture = [](DecodeEvidence& evidence) {
        --evidence.pictures;
        evidence.returned_ids.pop_back();
    };
    {
        // The first Jetson run: 69 pictures of a 70-AU clip, 60 requested, no
        // LAST, time limit. Never "69 of 60 requested" as a shortfall.
        DecodeEvidence run = idle_decode();
        lose_last_picture(run);
        run.idle_ended = false;
        run.timed_out = true;
        const DecodeVerdict verdict = assess_decode(run);
        expect(verdict.enough_pictures && !verdict.all_expected_pictures && verdict.completion == Completion::none,
               "69 pictures: enough, but one missing and no drain");
        expect(!mentions(verdict.incomplete, "fewer pictures than requested"), "69 >= 60 is no request shortfall");
        expect(mentions(verdict.incomplete, "pictures missing: 69 of 70 expected"), "the missing picture is named");
        expect(mentions(verdict.incomplete, "timestamp of 1 queued access unit(s), first 70"), "and identified");
        expect(mentions(verdict.incomplete, "never returned V4L2_BUF_FLAG_LAST"), "the missing LAST is named");
        expect(mentions(verdict.incomplete, "time limit reached"), "the time limit is named");
        expect(verdict.failures.empty() && !verdict.complete(), "incomplete, not failed");
    }
    {
        const DecodeVerdict good = assess_decode(complete_decode());
        expect(good.complete() && good.completion == Completion::last_flag && good.notes.empty(),
               "all pictures, LAST and OUTPUT back is complete");
        const DecodeVerdict idle = assess_decode(idle_decode());
        expect(idle.complete() && idle.completion == Completion::all_pictures_then_idle,
               "all pictures then the measured idle bound completes without LAST");
        expect(mentions(idle.notes, "WITHOUT V4L2_BUF_FLAG_LAST") && mentions(idle.notes, "V4L2_EVENT_EOS arrived"),
               "the weaker basis is labelled");
        auto weaker = idle_decode();
        lose_last_picture(weaker);
        expect(completion_of(weaker) == Completion::none, "a missing picture is not completed by idling");
        weaker = idle_decode();
        weaker.returned_ids[1] = weaker.returned_ids[0];
        expect(completion_of(weaker) == Completion::none, "the right total with a repeat is not complete");
        expect(mentions(assess_decode(weaker).failures, "picture timestamp 1 was returned 2 times"), "repeat named");
        weaker = idle_decode();
        weaker.idle_ended = false;
        expect(completion_of(weaker) == Completion::none, "no idle bound, no completion without LAST");
        weaker = idle_decode();
        weaker.outputs_back = false;
        expect(completion_of(weaker) == Completion::none, "an OUTPUT buffer outstanding blocks it");
        weaker = idle_decode();
        weaker.timed_out = true;
        expect(completion_of(weaker) == Completion::none, "a time limit is never completion");
        weaker = idle_decode();
        weaker.drain_accepted = false;
        expect(completion_of(weaker) == Completion::none, "no accepted drain request, no completion");
        weaker = idle_decode();
        weaker.io_failures = {"VIDIOC_DQBUF(CAPTURE) failed: errno 5"};
        expect(completion_of(weaker) == Completion::none && !assess_decode(weaker).failures.empty(),
               "an I/O error is a failure, never completion");
        weaker = idle_decode();
        weaker.generated_pictures.reset();
        weaker.reference_pictures.reset();
        expect(completion_of(weaker) == Completion::none
                   && mentions(assess_decode(weaker).incomplete, "no independent picture count"),
               "the splitter's own count is not enough");
        weaker = idle_decode();
        weaker.generated_pictures = 71;
        expect(completion_of(weaker) == Completion::none
                   && mentions(assess_decode(weaker).incomplete, "splitter found 70")
                   && mentions(assess_decode(weaker).incomplete, "disagree"),
               "a splitter undercount and disagreeing counts are named");
        weaker = idle_decode();
        weaker.idle_ms = 100;
        const DecodeVerdict diagnostic = assess_decode(weaker);
        expect(diagnostic.completion == Completion::short_idle && diagnostic.diagnostic && !diagnostic.complete()
                   && mentions(diagnostic.incomplete, "diagnostic run"),
               "a shorter idle bound is diagnostic only");
        weaker = idle_decode();
        weaker.quiet_ms = 2999;
        expect(completion_of(weaker) == Completion::short_idle, "the quiet period is measured, not assumed");
        auto changed = complete_decode();
        changed.requested = 90;
        expect(mentions(assess_decode(changed).incomplete, "fewer pictures than requested: 70 decoded, 90 requested")
                   && !mentions(assess_decode(changed).incomplete, "drain incomplete"),
               "request shortfall named, a complete drain not blamed");
        changed = complete_decode();
        changed.outputs_back = false;
        changed.idle_ended = true;
        expect(mentions(assess_decode(changed).incomplete, "OUTPUT buffers were still outstanding"),
               "outstanding OUTPUT buffers named");
        changed = complete_decode();
        changed.error_buffers = 1;
        expect(!assess_decode(changed).failures.empty(), "an ERROR buffer is a failure");
        changed = complete_decode();
        changed.pictures = 0;
        changed.returned_ids.clear();
        expect(!assess_decode(changed).failures.empty(), "no picture at all is a failure");
        changed = complete_decode();
        changed.pictures = 71;
        changed.returned_ids.push_back(99);
        expect(mentions(assess_decode(changed).failures, "more pictures than expected")
                   && mentions(assess_decode(changed).failures, "timestamp no access unit was queued with"),
               "extra and unknown pictures are failures");
        changed = idle_decode();
        changed.drain_accepted = false;
        const DecodeVerdict refused = assess_decode(changed);
        expect(mentions(refused.failures, "refused the drain request") && refused.integrity.empty(),
               "a refused drain fails the method, not the decoder's integrity");
    }
    {
        // LAST completes a decode only as the answer to an accepted request.
        auto stray = complete_decode();
        stray.drain_issued = stray.drain_accepted = false;
        expect(completion_of(stray) == Completion::none && !assess_decode(stray).complete()
                   && mentions(assess_decode(stray).incomplete, "a LAST that is not the drain's"),
               "LAST with no drain issued completes nothing");
        for (auto changed : {complete_decode(), idle_decode()}) {
            changed.source_change_while_streaming = true;
            expect(completion_of(changed) == Completion::none && !selects_drain(assess_decode(changed)),
                   "a SOURCE_CHANGE while streaming disqualifies both completion bases");
        }
        stray = complete_decode();
        stray.unsolicited_last = true;
        expect(completion_of(stray) == Completion::none, "a LAST before the request completes nothing");
        auto empty = complete_decode();
        empty.pictures = 0;
        empty.returned_ids.clear();
        expect(assess_decode(empty).integrity.empty() && !assess_decode(empty).failures.empty(),
               "no picture fails the decode without being method-independent");
    }
    {
        expect(selects_drain(assess_decode(complete_decode())) && selects_drain(assess_decode(idle_decode())),
               "a clean drain with every picture selects its method");
        DecodeEvidence lossy = complete_decode(); // LAST, OUTPUT back, 69 of 70
        lose_last_picture(lossy);
        expect(assess_decode(lossy).completion == Completion::last_flag && !selects_drain(assess_decode(lossy)),
               "LAST alone never selects a method");
        DecodeEvidence errored = idle_decode();
        errored.output_error_buffers = 1;
        expect(completion_of(errored) == Completion::none && !selects_drain(assess_decode(errored)),
               "an OUTPUT error blocks completion without LAST and the selection");
    }
    {
        expect(outcome_of(true, true, true, true).status == kExitFailed, "failure outranks everything");
        expect(std::string{outcome_of(false, true, false, false).name} == "diagnostic", "diagnostic named");
        expect(outcome_of(false, false, true, true).status == kExitIncomplete, "incomplete outranks decode-only");
        expect(outcome_of(false, false, false, true).status == kExitDecodeOnly, "decode only is not exit 0");
        expect(outcome_of(false, false, false, false).status == kExitComplete, "complete");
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
        // §8: both phases need no ERROR buffer and a cleanly finished drain.
        const RestartEvidence good{true, assess_decode(idle_decode()), assess_decode(idle_decode()), 0, true, false,
                                   true, true};
        expect(assess_restart(good).pass() && assess_restart(good).reasons().empty(), "complete restart passes");
        auto broken = good;
        auto errored = complete_decode();
        errored.error_buffers = 1;
        broken.before = assess_decode(errored);
        expect(!assess_restart(broken).pass(), "an ERROR buffer before the restart blocks the pass");
        broken = good;
        auto unfinished = complete_decode();
        unfinished.outputs_back = false;
        broken.before = assess_decode(unfinished);
        expect(!assess_restart(broken).pass(), "an unfinished drain before the restart blocks the pass");
        broken = good;
        broken.decode = assess_decode(errored);
        expect(!assess_restart(broken).pass() && !assess_restart(broken).failures.empty(),
               "an ERROR buffer after the restart fails it");
        broken = good;
        auto lost = complete_decode(); // LAST, 69 of 70, 60 requested
        lose_last_picture(lost);
        broken.decode = assess_decode(lost);
        expect(!assess_restart(broken).pass(), "LAST with a picture missing is no restart pass");
        // Both drains clean, as the owner's bot required of #295: STOP (or the
        // drain request) accepted, no errored buffer even on LAST, no time limit.
        for (const bool before : {true, false}) {
            for (const int fault : {0, 1, 2, 3}) {
                auto dirty = complete_decode();
                dirty.drain_accepted = fault != 0;
                dirty.error_buffers = fault == 1 ? 1U : 0U;
                dirty.timed_out = fault == 2;
                dirty.output_error_buffers = fault == 3 ? 1U : 0U;
                broken = good;
                (before ? broken.before : broken.decode) = assess_decode(dirty);
                expect(!restart_drains_clean(broken) && !assess_restart(broken).pass(),
                       "an unclean drain in either phase is no restart pass");
            }
        }
        expect(restart_drains_clean(good), "two clean drains");
        broken = good;
        broken.source_changes_after_restart = 1;
        expect(!assess_restart(broken).failures.empty(), "SOURCE_CHANGE after restart fails");
        broken = good;
        broken.identities_match = false;
        expect(!assess_restart(broken).failures.empty(), "changed identities fail");
        broken = good;
        broken.output_from_unrecorded_buffer = true;
        expect(!assess_restart(broken).failures.empty(), "output from an unrecorded buffer fails");
        broken = good;
        broken.any_pixel_pass = false;
        expect(!assess_restart(broken).failures.empty(), "no pixel pass fails");
        broken = good;
        broken.pixels_checked = false;
        expect(!assess_restart(broken).pass() && mentions(assess_restart(broken).reasons(), "no pixel check"),
               "without a pixel check there is no pass, and it says why");
        broken = good;
        broken.restarted = false;
        expect(!assess_restart(broken).pass(), "no restart, no pass");
    }
    {
        const std::uint8_t bytes[] = {'a'};
        expect(fnv1a64(bytes, 1) == 0xaf63dc4c8601ec8cULL, "FNV-1a 64 reference value");
        const std::vector<PixelSample> same{{0, 0, 7}, {1, 1, 8}};
        const std::vector<PixelSample> other{{0, 0, 7}, {1, 1, 9}};
        const auto record = [](std::uint64_t modifier, std::uint32_t pitch, std::vector<PixelSample> samples,
                               unsigned attempts = 2) {
            return ImportRecord{true, modifier, pitch, attempts, std::move(samples)};
        };
        // Modifiers 1 and 2 sample alike at both pitches; modifier 3 changes
        // with the pitch; modifier 4 imports at one pitch only.
        const std::vector<ImportRecord> records{
            record(1, 1920, same), record(1, 2048, same), record(2, 1920, same), record(2, 2048, same),
            record(3, 1920, same), record(3, 2048, other), record(4, 1920, same), record(4, 2048, {}),
        };
        const SampleScope scope{2, 2};
        const auto findings = pitch_findings(records, scope);
        expect(findings.size() == 4, "one finding per modifier");
        if (findings.size() == 4) {
            expect(findings[0].effect == PitchEffect::matching && findings[0].frames == 2 && findings[0].indices == 2,
                   "matching, with the sample stated");
            expect(findings[2].effect == PitchEffect::pixels_differ, "pitch changes the pixels");
            expect(findings[3].effect == PitchEffect::untested && findings[3].failed == std::vector<std::uint32_t>{2048},
                   "one imported pitch proves nothing; the failed one is listed");
        }
        const auto few_frames = pitch_findings(records, SampleScope{3, 2});
        expect(few_frames[0].effect == PitchEffect::untested
                   && few_frames[0].untested_reason == "sampled 2 of the 3 frames needed",
               "too few frames prove no match");
        expect(few_frames[2].effect == PitchEffect::pixels_differ, "a difference is conclusive on any sample");
        expect(pitch_findings(records, SampleScope{2, 7})[0].untested_reason == "covered 2 of 7 CAPTURE indices",
               "every CAPTURE index must be sampled");
        const auto classes = matching_classes(records, scope);
        expect(classes == std::vector<int>({0, 0, 0, 0, 0, 1, 0, -1}),
               "matching candidates share one class; a failed import has none");
        expect(matching_classes(records, SampleScope{2, 3})[0] == -1, "an uncovered sample is in no class");
        // A modifier attribute that is absent is its own entry, not modifier 0.
        expect(pitch_findings({ImportRecord{false, 0, 64, 1, {{0, 0, 1}}}, ImportRecord{true, 0, 128, 1, {{0, 0, 1}}}},
                              SampleScope{1, 1})
                       .size()
                   == 2,
               "no-modifier and LINEAR (0) are distinct");
    }
    {
        expect(planned_sweep_frame(0, 3, 60) && planned_sweep_frame(2, 3, 60) && !planned_sweep_frame(3, 3, 60),
               "the sweep takes the leading frames");
        expect(planned_sweep_frame(7, 3, 60) && planned_sweep_frame(59, 3, 60) && !planned_sweep_frame(60, 3, 60),
               "then frames spread to the last checked one");
        expect(planned_sweep_frames(3, 60) == 12, "12 planned frames of 60");
    }
    {
        // The whole run against the mock decoder as measured.
        mock::Scenario scenario;
        const RunReport report = scenario.run();
        expect(report.status == kExitComplete, "mock run: complete");
        expect(report.json.find("\"restart_pass\":true") != std::string::npos, "mock run: restart passes");
    }
    // ---- whole runs against the mock decoder (review of PR #299) --------------
    const auto has = [](const RunReport& report, const char* text) { return report.json.find(text) != std::string::npos; };
    const auto restart_passed = [&has](const RunReport& report) { return has(report, "\"restart_pass\":true"); };
    {
        namespace gpu = aa::consumer::gpu;
        mock::Scenario refused;
        gpu::FingerprintSources sources;
        sources.nv_tegra_release_path.clear();
        record_platform_fingerprint(refused.config, gpu::collect_platform_fingerprint(sources));
        const RunReport refusal = refused.run();
        expect(refusal.status == kExitIncomplete && restart_passed(refusal)
                   && has(refusal, "\"platform_fingerprint\":null")
                   && has(refusal, "\"incomplete_reasons\":[\"platform fingerprint unavailable: l4t_release_unreadable\"]"),
               "refused fingerprint: incomplete with the refusal cause and completed restart evidence");

        gpu::PlatformFingerprint complete;
        complete.module = "module";
        complete.decoder_library = "/lib/test.so";
        complete.decoder_library_digest = "fnv1a64:0000000000000000:1";
        struct MissingField {
            std::string gpu::PlatformFingerprint::*member;
            const char* reason;
        };
        for (const auto& field : {MissingField{&gpu::PlatformFingerprint::module, "platform fingerprint missing module"},
                                  MissingField{&gpu::PlatformFingerprint::decoder_library,
                                               "platform fingerprint missing decoder_library"},
                                  MissingField{&gpu::PlatformFingerprint::decoder_library_digest,
                                               "platform fingerprint missing decoder_library_digest"}}) {
            mock::Scenario partial;
            gpu::FingerprintResult platform;
            platform.fingerprint = complete;
            ((*platform.fingerprint).*field.member).clear();
            record_platform_fingerprint(partial.config, platform);
            const RunReport report = partial.run();
            const auto reason = std::string{"\"incomplete_reasons\":["} + json_string(field.reason) + "]";
            const auto fingerprint = "\"platform_fingerprint\":" + json_string(platform.fingerprint->canonical());
            expect(report.status == kExitIncomplete && restart_passed(report) && has(report, reason.c_str())
                       && has(report, fingerprint.c_str()),
                   field.reason);
        }
        mock::Knobs knobs;
        knobs.duplicate_timestamp_at = 1;
        expect(refused.run(knobs).status == kExitFailed, "decode failure outranks a refused fingerprint");
    }
    {
        // P2-1: totals alone call a run complete with a picture missing.
        mock::Knobs knobs;
        knobs.duplicate_timestamp_at = 1;
        const RunReport report = mock::Scenario{}.run(knobs);
        expect(report.status == kExitFailed, "P2-1: a repeated picture timestamp fails the run");
        expect(has(report, "returned 2 times"), "P2-1: the repeated identity is named");
        knobs = {};
        knobs.unknown_timestamp_at = 2;
        expect(mock::Scenario{}.run(knobs).status == kExitFailed, "P2-1: a timestamp nobody queued fails the run");
        knobs = {};
        knobs.capture_error_at_end = true;
        expect(mock::Scenario{}.run(knobs).status == kExitFailed, "P2-1: an unexpected CAPTURE dequeue error fails");
        knobs = {};
        knobs.fail_requeue_after = 3;
        expect(mock::Scenario{}.run(knobs).status == kExitFailed, "P2-1: a failed CAPTURE requeue fails");
    }
    {
        mock::Scenario zero;
        zero.config.idle_ms = 0;
        zero.config.qualifying_idle_ms = 3000;
        const RunReport report = zero.run();
        expect(report.status == kExitIncomplete, "P2-1: an idle bound below the measured one never qualifies");
        expect(has(report, "\"outcome\":\"diagnostic\""), "P2-1: a shorter idle bound is labelled diagnostic");
        // The splitter sees one picture fewer than generation produced.
        mock::Scenario undercount;
        undercount.config.expected_pictures = undercount.pictures + 1;
        expect(undercount.run().status == kExitIncomplete, "P2-1: the generated count is checked, not the splitter's");
        // No generation count: the software decode's frame count stands in.
        mock::Scenario reference_count{8, 9};
        reference_count.config.expected_pictures.reset();
        expect(reference_count.run().status == kExitIncomplete, "P2-1: the reference's frame count is checked");
    }
    {
        // P2-2: a short clip queues everything before CAPTURE is streaming.
        mock::Scenario scenario{3};
        scenario.config.drains = {DrainMethod::decoder_cmd_stop};
        mock::Knobs knobs;
        knobs.stop_flushes = true;
        knobs.sets_last = true;
        const RunReport report = scenario.run(knobs);
        expect(mock::state().stops > 0 && mock::state().stops_before_capture_streaming == 0,
               "P2-2: STOP waits for CAPTURE STREAMON");
        expect(report.status == kExitComplete && has(report, "\"drain_completed_by\":\"decoder_cmd_stop\""),
               "P2-2: a STOP sent while streaming drains");
        expect(mock::state().capture_dequeues_after_last == 0, "P2-2: no CAPTURE dequeue after LAST");
        // An inconclusive STOP is followed by a fresh trial, not mixed with it.
        const RunReport measured = mock::Scenario{}.run();
        expect(mock::state().opens >= 2 && has(measured, "\"trials\":[{\"method\":\"decoder_cmd_stop\""),
               "P2-2: the empty buffer is tried on a fresh handle");
        const auto decode = measured.json.find("\"decode\":{");
        expect(decode != std::string::npos
                   && measured.json.find("decoder_cmd_stop", decode) > measured.json.find("\"sweep\":", decode),
               "P2-2: the measured decode saw one drain request only");
        // LAST alone never selects a method: this STOP drains to LAST with all
        // OUTPUT buffers back, but loses a picture. The empty buffer does not.
        mock::Knobs lossy;
        lossy.stop_loses_picture = true;
        const RunReport fallback = mock::Scenario{}.run(lossy);
        expect(mock::state().opens == 2 && has(fallback, "\"decode\":{\"drain_method\":\"empty_output_buffer\""),
               "P2-a: a STOP that reached LAST with a picture missing is not selected");
        expect(fallback.status == kExitComplete && restart_passed(fallback), "P2-a: the next method completes the run");
    }
    {
        // An OUTPUT buffer flagged ERROR is as unclean as a CAPTURE one, in
        // the drain trial, the measured decode and the decode after a restart.
        mock::Knobs knobs;
        knobs.output_error_after_restart = true;
        RunReport report = mock::Scenario{}.run(knobs);
        expect(report.status == kExitFailed && !restart_passed(report) && has(report, "\"drains_clean\":false"),
               "P2-b: an OUTPUT error after the restart fails the run and drains_clean");
        expect(has(report, "OUTPUT buffer(s) flagged ERROR"), "P2-b: it is reported");
        mock::Scenario single;
        single.config.drains = {DrainMethod::empty_output_buffer};
        knobs = {};
        knobs.output_error_on_open = 1;
        report = single.run(knobs);
        expect(report.status == kExitFailed && !restart_passed(report) && has(report, "\"drains_clean\":false")
                   && has(report, "\"output_error_buffers\":1"),
               "P2-b: an OUTPUT error in the measured decode fails the run, counted");
        report = mock::Scenario{}.run(knobs); // auto: handle 1 is the STOP trial
        expect(report.status == kExitFailed && has(report, "trial decoder_cmd_stop: decoder returned 1 OUTPUT"),
               "P2-b: an OUTPUT error in a drain trial fails the run");
    }
    {
        // P2-3: a second decode that lost a picture is not a restart pass.
        mock::Knobs knobs;
        knobs.sets_last = true;
        knobs.stop_flushes = true;
        knobs.restart_drops_picture = 7; // past --check-frames: the pixel gate still passes
        RunReport report = mock::Scenario{}.run(knobs);
        expect(!restart_passed(report), "P2-3: 7 of 8 pictures after the restart is no pass");
        expect(report.status == kExitIncomplete, "P2-3: a picture lost after the restart is exit 3, as before it");
        // Complete second decodes that fail the restart must not exit 0.
        knobs = {};
        knobs.restart_source_change = true;
        report = mock::Scenario{}.run(knobs);
        expect(!restart_passed(report) && report.status == kExitFailed, "P2-3: SOURCE_CHANGE after restart fails");
        knobs = {};
        knobs.restart_replaces_plane = 0;
        report = mock::Scenario{}.run(knobs);
        expect(!restart_passed(report) && report.status == kExitFailed, "P2-3: changed identities fail");
        knobs = {};
        knobs.second_clip_garbage = true;
        report = mock::Scenario{}.run(knobs);
        expect(!restart_passed(report) && report.status == kExitFailed, "P2-3: wrong pixels after restart fail");
        // Without references nothing about the layout was checked.
        mock::Scenario decode_only;
        decode_only.config.reference.clear();
        decode_only.config.second_reference.clear();
        report = decode_only.run();
        expect(report.status == kExitDecodeOnly && has(report, "\"outcome\":\"decode_only\""),
               "P2-3: a run without pixel checks says so");
        mock::Scenario half;
        half.config.second_reference.clear();
        expect(half.run().status == kExitDecodeOnly, "P2-3: a restart without pixel checks says so");
    }
    {
        // P2-4: only plane 1 of one index moved to another allocation.
        mock::Knobs knobs;
        knobs.restart_replaces_plane = 1;
        const RunReport report = mock::Scenario{}.run(knobs);
        expect(!restart_passed(report) && report.status == kExitFailed, "P2-4: every plane's identity is checked");
    }
    {
        // P3: pitch matters only on a CAPTURE index the first frames never use.
        mock::Knobs knobs;
        knobs.pitch_matters_on_index = 4;
        RunReport report = mock::Scenario{}.run(knobs);
        expect(has(report, "\"finding\":\"pixels_differ\""), "P3: the sweep covers every CAPTURE index");
        report = mock::Scenario{}.run();
        expect(has(report, "\"finding\":\"matching_sampled_pixels\"") && has(report, "\"indices_covered\":5,\"indices_total\":5"),
               "P3: a match states its frames and indices");
        // Three pictures cannot cover five indices.
        report = mock::Scenario{3}.run();
        expect(has(report, "\"finding\":\"untested\"") && !has(report, "\"finding\":\"matching_sampled_pixels\""),
               "P3: an uncovered sample proves no match");
    }
    // ---- owner-bot review of 4ce97034 -----------------------------------------
    {
        // §8's single IDR: STOP withholds the only picture, the empty buffer
        // delivers it. The exploratory trial's shortfall is not the run's.
        mock::Scenario single{1};
        single.config.sweep_frames = 1;
        const RunReport report = single.run();
        expect(mock::state().opens == 2 && has(report, "\"decode\":{\"drain_method\":\"empty_output_buffer\""),
               "bot-1: the one-picture clip falls back to the empty buffer");
        expect(report.status == kExitComplete && restart_passed(report),
               "bot-1: a zero-picture STOP trial does not poison the fallback");
        // The same zero pictures from the measured decode stay a failure.
        mock::Scenario stop_only{1};
        stop_only.config.sweep_frames = 1;
        stop_only.config.drains = {DrainMethod::decoder_cmd_stop};
        expect(stop_only.run().status == kExitFailed, "bot-1: a measured decode with no picture still fails");
    }
    {
        // LAST before any drain request: two OUTPUT buffers are both busy when
        // the eighth AU is queued, so the empty buffer cannot go out yet.
        mock::Scenario scenario;
        scenario.config.output_buffers = 2;
        scenario.config.drains = {DrainMethod::empty_output_buffer};
        mock::Knobs knobs;
        knobs.unsolicited_last_at = 8;
        RunReport report = scenario.run(knobs);
        expect(report.status != kExitComplete && !restart_passed(report),
               "bot-2: a LAST before the drain request completes nothing");
        expect(!has(report, "\"drain_completed_by\":\"") && has(report, "\"unsolicited_last\":true")
                   && !has(report, "\"last_seen\":true,\"waited_ms\""),
               "bot-2: no method is credited with it");
        // With a free slot the request would follow in the same pass: the LAST
        // already waiting is still dequeued first.
        mock::Scenario roomy{4};
        roomy.config.drains = {DrainMethod::decoder_cmd_stop};
        knobs.unsolicited_last_at = 4;
        report = roomy.run(knobs);
        expect(report.status != kExitComplete && !restart_passed(report),
               "bot-2: a LAST already waiting is not credited to STOP");
        // A LAST at a source-change boundary is no drain either.
        mock::Scenario boundary;
        boundary.config.drains = {DrainMethod::empty_output_buffer};
        knobs = {};
        knobs.sets_last = true;
        knobs.drain_raises_source_change = true;
        report = boundary.run(knobs);
        expect(report.status != kExitComplete && !restart_passed(report) && has(report, "\"unsolicited_last\":true"),
               "bot-2: a LAST with a SOURCE_CHANGE does not qualify the drain");
        // The same boundary without LAST: the pool is not renegotiated, so
        // idling with every picture back completes nothing either.
        mock::Scenario silent;
        silent.config.drains = {DrainMethod::empty_output_buffer};
        knobs = {};
        knobs.drain_raises_source_change = true;
        report = silent.run(knobs);
        const auto measured = report.json.find("\"decode\":{");
        const auto sweep = report.json.find("\"sweep\":");
        expect(measured != std::string::npos
                   && report.json.find("\"completion_basis\":\"none\"", measured) < sweep,
               "bot-4: a SOURCE_CHANGE while streaming blocks completion without LAST");
        expect(report.status == kExitIncomplete && !restart_passed(report) && has(report, "\"drains_clean\":false")
                   && has(report, "SOURCE_CHANGE while CAPTURE was streaming"),
               "bot-4: no restart pass on that pool, and the cause is named");
    }
    {
        // An OUTPUT QBUF error other than EAGAIN is an I/O failure.
        mock::Scenario once;
        once.config.drains = {DrainMethod::empty_output_buffer};
        mock::Knobs knobs;
        knobs.output_qbuf_error_at = 2;
        RunReport report = once.run(knobs);
        expect(report.status == kExitFailed && !restart_passed(report)
                   && has(report, "VIDIOC_QBUF(OUTPUT) failed: errno 5"),
               "bot-3: a one-shot EIO on the third AU fails the run");
        knobs.output_qbuf_error_persists = true;
        mock::Scenario always;
        always.config.drains = {DrainMethod::empty_output_buffer};
        report = always.run(knobs);
        expect(report.status == kExitFailed && has(report, "VIDIOC_QBUF(OUTPUT) failed: errno 5"),
               "bot-3: a persistent EIO is an I/O failure, not just a short run");
        knobs = {};
        knobs.output_qbuf_error_at = 2;
        knobs.output_qbuf_errno = EAGAIN;
        mock::Scenario transient;
        expect(transient.run(knobs).status == kExitComplete, "bot-3: EAGAIN is retried");
    }
    if (failures != 0) {
        std::fprintf(stderr, "%d self-test failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::puts("gpu-layout-probe self-test: PASS");
    return EXIT_SUCCESS;
}
