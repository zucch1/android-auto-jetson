# Wireless session receipt

Build: commit `8db69a23591b09cb3d9e2f058fe075422e7d12f8`, configuration digest `5ef6440ffbc0b3eba7d5dc71e8848485e8696d54a2738b785639dae019eeb364`.

The `session` fields in `wireless.json` come from two runs of this build on 2026-12-24 (EST):

- **7200 s stage**, 13:00 to 15:01: everything except the inputs.
- **Live checks**, 10:56 to 11:07: `inputs_forwarded` and the phone's versions.

The receiver and the test display had the same digests in both runs. The helper's digest was recorded only for the live checks. For the performance runs, the journal shows the helper being installed from the same build directory, and the run script checked that its source was a clean checkout of this commit.

## 7200 s stage

| Observation | Evidence |
| --- | --- |
| RFCOMM channel 8 | At 12:18:03.957 BlueZ logged the helper's Android Auto service listening on channel 8. The same helper process served both stages. The phone connected to that service at 13:00:53.878. |
| Bootstrap completed | The helper logged `wireless_handshake_complete` at 13:01:03.154. |
| TLS handshake completed (`aap_tls_authenticated`) | There is no separate TLS log line. This build marks a wireless session `active` only after the TLS handshake has finished and a channel is open, so the `active` line below shows it. It does not prove which phone it is: the approved-phone list and the Bluetooth bond do that. |
| Confirmed active | `active` at monotonic 1190391.235 s, `stopping` at 1197614.201 s, with no drop between them. |
| Video | 375511 frames decoded in the measured window, 1920x1080 at 60, H.264, shown through GPU zero copy. The receiver took in 376528 over the whole session. |
| Audio | 169193 completed audio writes in the receiver log for the whole session. |

## Inputs

`inputs_forwarded` is 56. **The receiver does not log or count the touches it forwards, so this number is derived, not read from the receiver.**

What was recorded:

- The test display sent 56 touch events and dropped none (`input_sent`, `input_dropped`). A tap is two events, finger down and finger up, so this is 28 taps: four in each of seven rounds.
- The rounds were one after the start, one after the receiver restart and one after each of five Wi-Fi drops. The display reported `projecting` at the end of each, and the session was `active` throughout each.
- The receiver's error output for the whole run has seven lines, and all of them are sessions ending. This build prints `input forwarding` and the error there whenever it fails to send a touch to the phone.
- The operator looked at screenshots from four rounds: after the restart and after drops 1, 2 and 4. In each, the phone had opened the app that was tapped. The screenshots were then deleted, so this rests on the operator's notes.

Together these show that touches reached the phone and worked in those four rounds. For the other three rounds (the first, and after drops 3 and 5) there is no failure on record, but nobody looked at the phone's response. The receiver can also discard a touch without an error, for example while its screen is hidden or its queue of 64 is full. Nothing suggests that happened: video was being shown in every round, and each round sent only eight events.

The performance stages also dragged the map through the test display, 1192 and 4695 times. Their forwarded touches were not counted, so they are not included.

## Phone

- The 600 s smoke before the performance runs recorded the model as SM-A266U, a Galaxy A26.
- The live checks read Android 16 and Android Auto 18.2.664664-release over adb. The performance runs, about an hour later, did not read the versions again.

## Helper processor use (#481)

Over 60 s of projection with audio in the live checks, the helper used 5.3% of one core and its child processes 0.5%.
