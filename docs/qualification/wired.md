# Wired qualification evidence

**Status: complete for commit `9d3b552f`.** `check_wired.py` passes on [wired.json](wired.json). It checks the evidence against the contract; it does not prove that the release package behaves the same ([#191](https://github.com/zucch1/android-auto-jetson/issues/191)).

Everything was measured on a Jetson Orin Nano with the Samsung Galaxy A26 on a USB cable, with a release build, 1080p60 video and GPU zero copy. Sound went to a private silent output.

## Results

| Evidence | Result | What was measured |
| --- | --- | --- |
| Projection | PASS | Pictures, sound and input present; started in 4.2 s (limit 15 s). [Result](wired/projection-result.json) |
| 30 minutes, moving map | PASS | No frame dropped, no sound lost, no crash. [Result](wired/perf-30m-result.json) |
| Two hours, moving map | PASS | No frame dropped, no sound lost, no crash. [Result](wired/soak-2h-result.json), [session log](wired/soak-2h-session.jsonl) |
| Recovery, six cases | PASS | See below. [Result](wired/recovery-result.json), [log](wired/recovery-log.jsonl) |

| Measured | 30 minutes | Two hours | Limit |
| --- | --- | --- | --- |
| Sound delay, worst | 13.2 ms | 9.8 ms | 200 ms |
| Sound and picture apart, 99th percentile | 30.4 ms | 31.3 ms | 50 ms |
| Sound and picture apart, worst 5 s average | 16.1 ms | 17.1 ms | 40 ms |
| Receiver memory, peak | 58.3 MB | 58.4 MB | 250 MB |
| Receiver memory growth | 1.3% | 1.3% | 10% |
| Receiver processor use, sustained | 7.0% of one core | 7.0% of one core | 50% |
| Pictures decoded per second, average | 52.2 | 52.2 | not judged |

| Recovery case | Time | Limit |
| --- | --- | --- |
| Cable disconnected and connected again | 4.4 s | 5 s |
| Receiver restarted | 7.7 s | 10 s |
| Display restarted | 5.7 s | 10 s |
| Phone screen off and on | 4.4 s, projection never stopped | 5 s |
| Android Auto killed on the phone | 5.5 s | 10 s |
| Phone that isn't on the approved list | refused in 1.4 s | 5 s |

Times run from the disturbance until pictures, sound and input all work again, or until the refusal. The three restarts have a 10 s limit by the owner's decision of 2026-12-25 ([#188](https://github.com/zucch1/android-auto-jetson/issues/188)).

## What this does not show

The full list is under `limitations` in `wired.json`. The main points:

- **Unknown phone:** there was no second phone. The A26 was refused while the approved list named another serial, then accepted with the real list. Two phones attached at once were not tested.
- **Two earlier runs failed.** This was the third full run that evening on the same build. Both times only the receiver restart failed, and both times the cause was in the test: slow commands over Wi-Fi, then a log line looked up a moment too early. The limits were not changed.
- **The cable was not pulled by hand.** The test disconnects the phone in the Jetson's USB driver.
- **One program is missing from the build record.** The provenance object names the wireless receiver instead of the wired one. The wired receiver's hash was recorded separately and was the same for the performance and recovery runs.
- **Nobody listened to the sound**, and phone calls were not tested.

## Dates

Performance ran on 2026-12-24 from 20:23 to 22:55 EST, projection and recovery on 2026-12-25 from 20:37 to 20:40 EST.
