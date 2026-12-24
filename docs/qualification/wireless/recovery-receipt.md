# Restart and reconnect receipt

Both recoveries passed on the evaluated build, commit `8db69a23591b09cb3d9e2f058fe075422e7d12f8`, on 2026-12-24 from 10:56 to 11:07 EST. The phone was the A26 on channel 36, with a USB cable for adb and power. Times come from the receiver's and the display's logs and the test script's marks, which share the Jetson's monotonic clock.

## Receiver restart

The script stopped only the receiver and started it again. The display kept running and registered again by itself.

| From the restart request to | Time |
| --- | --- |
| Display registered again | 5.525 s |
| New session starts | 24.224 s |
| `active` | 25.463 s |
| First repaint (`elapsed_ms`, limit 60 s) | 26.060 s |
| First audio write | 28.442 s |

- **Video and audio:** 730 pictures and 349 audio writes during the 15 s of taps that followed.
- **Input:** 8 touch events sent, none dropped. The operator saw the phone open the tapped app. These are the test display's counts; [the session receipt](session-receipt.md#inputs) says what they do and don't show. The operator's notes are from screenshots that were then deleted.
- **Not automatic:** the script sent the transport settings again and told the display to start projection. In a car that is the job of the infotainment software.

## Reconnect after a Wi-Fi drop

The script turned the phone's Wi-Fi off over USB adb, waited 3 s and turned it on again, five times. All five recovered. Every time below is in seconds from just before the command that turned Wi-Fi off, so it includes the time adb took.

| Drop | Old session `stopping` | `active` | First picture | First audio write | `stopping` to `active` | Reason logged |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | 2.168 | 5.733 | 6.014 | 8.154 | 3.565 | `cancelled` |
| 2 | 5.107 | **10.151** | 10.415 | 12.879 | 5.044 | `transport_peer_silent` |
| 3 | 0.768 | 4.478 | 4.773 | 6.916 | 3.710 | `cancelled` |
| 4 | 5.071 | 9.838 | 10.187 | 12.522 | 4.766 | `transport_peer_silent` |
| 5 | 0.806 | 4.384 | 4.958 | 6.920 | 3.578 | `cancelled` |

- **Recorded value:** `elapsed_ms` is 10151.355, drop 2, the slowest of the five. The limit is 15 s.
- **Which clock:** the specification starts at `reconnecting`, a state the wireless receiver never enters. It ends the session (`stopping`, then `disconnected`) and starts a new one. The recorded value starts at the drop itself. That is the earliest possible start, so the result passes under any later one too.
- **Input:** 8 touch events sent after each drop, none dropped. The operator saw the phone open the tapped app after drops 1, 2 and 4, and did not look after drops 3 and 5. The same limits apply as for the restart above.

## No new pairing

The Bluetooth trace covers the restart and all five drops. It has no confirmation request, no completed pairing and no new link key. The approved-phone file and the helper's saved state did not change.

## Why the build changed

The earlier evidence was for `363a2573`. The same checks on that build, earlier the same day, failed: the first Wi-Fi drop recovered, but the receiver never noticed the second. It kept the dead session until the test ended about seven minutes later, and the third drop fell inside it. That is [#500](https://github.com/zucch1/android-auto-jetson/issues/500).

[#502](https://github.com/zucch1/android-auto-jetson/pull/502) fixed it by ending a session after 5 s in which nothing arrives from the phone, logged as `transport_peer_silent`. Drops 2 and 4 above ended that way. The fix changed the receiver, so the performance runs were repeated on the build that has it.

The new limit did not end a healthy session: not in 240 s of projection without audio in the live checks, and not in the 1800 s and 7200 s stages.

## Background from older builds

- **Unexplained drop (#318).** On 2026-12-06, build `4c4cb5b2`, one session dropped by itself and took 57.4 s to recover. The cause is still unknown. No session dropped by itself in the evaluated runs.
- **Older restart (#191).** Package `0.0.0+git149.g4a6e066791ef` repainted 22.343 s after a restart on 2026-11-23, but input was not tested.
