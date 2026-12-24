# Restart and reconnect receipt

**Neither recovery has been shown on the evaluated build (`363a2573`), and neither is complete.** The older restart below is background only, so every `recovery` field in `wireless.json` is null.

## Receiver restart: input missing

Packaged build `0.0.0+git149.g4a6e066791ef`, 2026-11-23 07:06 to 07:09 EST (#191).

| Observation | Result |
| --- | --- |
| Restart request to first repaint | 22.343 s |
| New session reached `active` | Yes, with no earlier session in the new process |
| Video | 856 pictures shown by the new display process in the saved log. #191 reports about 900 paints in the 30 s after the repaint. The difference was not explained. |
| Audio | 686 completed writes after the restart |
| Input | **Not tested.** All 300 touches were sent before the restart. |
| New pairing | None. The Bluetooth trace has no pairing exchange or new link key. |

The test script restarted the display as well, 3.753 s after the receiver. The display has since learned to register again by itself (#219), but that has not been checked over Wi-Fi.

## Reconnect after link loss: not measured

No run has broken the Wi-Fi link on purpose during projection and timed the recovery. All `session_reconnect` fields stay null.

- **One session dropped by itself and came back (#318).** On 2026-12-06, build `4c4cb5b2`, the receiver logged `stopping` and was `active` again 57.4 s later. Two access point attempts expired in between. The limit is 15 s. The cause is still unknown, so this may not have been a lost link, but it is a warning that the limit could be missed.
- **Other reconnects in the evidence don't count.** They followed a settings change or a deliberate stop.
- **An older Wi-Fi and adb test** took up to 31.7 s (`docs/capability-gate.md`). It had no Android Auto session.

## The start of the reconnect time is not logged

The specification starts the clock when the session enters `reconnecting`. The wireless receiver never enters that state. On link loss it ends the session (`stopping`, then `disconnected`) and starts a new one.
