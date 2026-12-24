# Access point receipt

- Build: commit `363a2573b7d10c99950c9aba462d11768d6e5356`, build artifact digest `360e3c968e96dd0dff848a5c409ca54f6fed5b408db647ba6da87ccf9b553cae`.
- Run: the 1800 s and 7200 s stages of 2026-12-23/24. Times are EST, from the Jetson's journal (NetworkManager and wpa_supplicant), read on 2026-12-24.
- Interface `wlP1p1s0`. The helper started the access point for each stage.

| | 1800 s stage | 7200 s stage |
| --- | --- | --- |
| NetworkManager starts the helper's access point | 23:51:51.972111 | 00:22:44.718248 |
| Frequency set | 5180 MHz | 5180 MHz |
| `AP-ENABLED` | 23:51:52.121337 | 00:22:44.790976 |
| Startup time | 149.226 ms | 72.728 ms |
| NetworkManager reports the connection activated | 23:51:52.396112 | 00:22:44.985927 |
| `AP-DISABLED` | 00:22:32.168022 | 02:23:25.388640 |

`startup_ms` is the slower of the two, 149.226 ms. It starts when NetworkManager logs that it is starting the connection and ends at `AP-ENABLED`. It leaves out the time before that: dropping the Jetson's normal Wi-Fi, loading the driver and starting the receiver. The older 4.223 s figure in `docs/capability-gate.md` starts at driver load, so the two can't be compared.

## Channel

A sampler read the radio every 5 s. All 363 samples in the first stage and all 1429 in the second showed an access point on channel 36 at 5180 MHz. The journal has no channel switch and no other `AP-DISABLED` in either stage. The phone also reported channel 36 at 5180 MHz before and after each stage.

## Country

- wpa_supplicant logged the regulatory domain set to US at 23:50:38, before the first access point started. It logged US again after each access point stopped.
- `iw reg get` on 2026-12-24 after the run showed one global domain, US, and no separate domain for the radio.
- The helper's `ap.conf` (last changed 2026-11-21) has `US`, `jurisdiction-confirmed` and channel 36. This is the operator's confirmation.
