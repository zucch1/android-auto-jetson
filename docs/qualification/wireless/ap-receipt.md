# Access point receipt

- Build: commit `8db69a23591b09cb3d9e2f058fe075422e7d12f8`, build artifact digest `396566d87fffc86d4590311a6cf840ee0e116bc4b8ba5c58e11d05123a8ceb82`.
- Run: the 1800 s and 7200 s stages of 2026-12-24. Times are EST, from the Jetson's journal (NetworkManager and wpa_supplicant).
- Interface `wlP1p1s0`. The helper started the access point for each stage.

| | 1800 s stage | 7200 s stage |
| --- | --- | --- |
| NetworkManager starts the helper's access point | 12:29:53.351594 | 13:00:53.021289 |
| Frequency set | 5180 MHz | 5180 MHz |
| `AP-ENABLED` | 12:29:53.492992 | 13:00:53.085279 |
| Startup time | 141.398 ms | 63.990 ms |
| NetworkManager reports the connection activated | 12:29:53.773121 | 13:00:53.342977 |
| `AP-DISABLED` | 13:00:26.737549 | 15:01:27.556677 |

`startup_ms` is the slower of the two, 141.398 ms. It starts when NetworkManager logs that it is starting the connection and ends at `AP-ENABLED`. It leaves out the time before that: dropping the Jetson's normal Wi-Fi, loading the driver and starting the receiver. The older 4.223 s figure in `docs/capability-gate.md` starts at driver load, so the two can't be compared.

## Channel

A sampler read the radio every 5 s. All 362 samples in the first stage and all 1428 in the second showed an access point on channel 36 at 5180 MHz. The journal has no channel switch and no other `AP-DISABLED` in either stage. The phone also reported channel 36 at 5180 MHz before and after each stage.

In both stages the phone joined the access point, left after 2 to 3 s and joined again about 1.3 s later. This was before the session became `active`. After that it stayed joined until the stage ended.

## Country

- wpa_supplicant logged the regulatory domain set to US at 12:18:06, before the first access point started. It logged US again after each access point stopped.
- The operator's confirmation is in the helper's `ap.conf`. It was read earlier on 2026-12-24, before these runs, and had `US`, `jurisdiction-confirmed` and channel 36. It was not read again. This build's helper exits at startup if the file has no confirmed country.
