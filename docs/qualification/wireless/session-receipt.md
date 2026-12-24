# Wireless session receipt

- Build: commit `363a2573b7d10c99950c9aba462d11768d6e5356`, configuration digest `5ef6440ffbc0b3eba7d5dc71e8848485e8696d54a2738b785639dae019eeb364`.
- Run: the 7200 s stage, 2026-12-24 00:22 to 02:23 EST. The helper came from the same build.

| Observation | Evidence |
| --- | --- |
| RFCOMM channel 8 | At 23:50:35.574 BlueZ logged the helper's Android Auto service listening on channel 8. The same helper process served both stages. The phone connected to that service at 00:22:48.970. |
| Bootstrap completed | The helper logged `wireless_handshake_complete` at 00:22:58.658. |
| TLS authenticated | There is no separate TLS log line. This build marks a wireless session `active` only after the TLS handshake has finished and a channel is open, so the `active` line below shows it. |
| Confirmed active | `active` at monotonic 1144907.907 s, `stopping` at 1152132.047 s, with no drop between them. |
| Video | 376645 frames decoded in the measured window, 1920x1080 at 60, H.264, shown through GPU zero copy. |
| Audio | 169198 completed audio writes in the receiver log for the whole session. |
| Input | **Not proven.** See below. |

## Input

The test display accepted 37739 touch commands in this stage and 9471 in the 1800 s stage. That log line means the display took the command. It does not mean the receiver forwarded it to the phone. The display can report how many it sent (`input_sent`), but nobody asked for its status in this run. `inputs_forwarded` stays null.

An older packaged build (`4a6e066`, #191) reported 300 inputs sent and none dropped on 2026-11-23. That is a different build, so it is not used here.

## Phone

- The 600 s smoke before this run recorded the model as SM-A266U, a Galaxy A26.
- Android 16 was recorded on this phone on 2026-12-23, earlier the same day (#274). It was not read during the run.
- The Android Auto version was not read for this run. The last recorded one is 18.1.664444-release, on 2026-12-14 (#430). The app can update itself, so the field stays null.
