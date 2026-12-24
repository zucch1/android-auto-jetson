# Wireless qualification evidence

**Status PENDING. Only enrolment is missing.** Pairing the phone again with both screens compared needs the owner. Until then three fields in `wireless.json` are null and the checker exits 1.

Everything else passed on 2026-12-24 with the A26 at 1080p60, using GPU zero copy. The evaluated build is a release build of commit `8db69a23` on main. `wireless.json` holds only evidence from that build. It replaces `363a2573`, which failed the reconnect check ([#500](https://github.com/zucch1/android-auto-jetson/issues/500)). Results from older builds are described in the receipts as background.

| Evidence | Result | What is recorded |
| --- | --- | --- |
| Target and phone | Proven | Orin Nano, JetPack 7.2.2-b56 (package version read earlier that day, not during these runs), L4T R39.2.2, kernel 6.8.12-1029-tegra. A26 with Android 16 and Android Auto 18.2.664664-release. |
| Receiver-hosted AP | Proven | Channel 36 at 5180 MHz, US, up in at most 142 ms. [Receipt](wireless/ap-receipt.md). |
| BlueZ and enrolment | Partly proven | Bond reused in the evaluated runs. The comparison, the helper recording the bond and a saved approval are missing. An older build has a partial record. [Receipt](wireless/enrolment-receipt.md). |
| Wireless projection | Proven | RFCOMM channel 8, bootstrap, TLS, ACTIVE, video, audio and 56 touch events. The receiver does not count forwarded touches. The receipt says what the 56 rests on. [Receipt](wireless/session-receipt.md). |
| 30-minute performance | Proven | PASS. AP up for 1833 s, helper peak 12.4 MB, no crashes. [Result](wireless/perf-30m-result.json), [receipt](wireless/perf-30m-receipt.json). |
| Two-hour soak | Proven | PASS. AP up for 7234 s, helper peak 12.5 MB, no crashes. [Result](wireless/soak-2h-result.json), [receipt](wireless/soak-2h-receipt.json). |
| Receiver restart | Proven | Picture back after 26.1 s (limit 60 s), with audio and input. [Receipt](wireless/recovery-receipt.md). |
| Reconnect after a Wi-Fi drop | Proven, wording open | Five of five recovered. The slowest was `active` 10.2 s after Wi-Fi was turned off (limit 15 s). The start of the clock is not agreed, see below. [Receipt](wireless/recovery-receipt.md). |
| Limitations | Recorded | See `limitations` in `wireless.json`. |
| Provenance | Recorded | Copied from the native results. Both runs carry the same object. |

## Live observation still needed

This needs the owner, because it removes the phone's existing pairing. Use the A26 and the evaluated build.

**Enrolment.** Forget the phone in Android Auto and on both Bluetooth sides, then add it again. Someone compares the numbers on both screens and accepts. Keep the times for the acceptance, the helper's bond record and the write of the approved-phone file. Then reconnect once without pairing.

## Proposed specification change

`session_reconnect.elapsed_ms` starts when the session enters `reconnecting`, but the wireless receiver never enters that state. It ends the session and starts a new one.

**Recommendation:** start the wireless clock at the drop itself, and stop it at the next `active`. The 15 s limit and the checker would not change.

An earlier version of this page proposed starting at the old session's `stopping` event. That leaves out the time the receiver needs to notice the drop, which was 0.8 to 5.1 s in the five drops. The driver waits through that time too.

The result passes either way: the slowest drop took 10.2 s from the drop and 5.0 s from `stopping`. This needs the owner's agreement, so the specification below is unchanged.

The installed-system observations in [#191](https://github.com/zucch1/android-auto-jetson/issues/191) give context for the restart and consumer re-registration checks. Cite the evaluated build and retain the observations supporting each claim. The #191 short projection windows do not supply either #186 performance result.

## Typed manifest specification

Every listed field is required. Objects have exactly the listed keys except the native performance provenance object, whose shape comes from the native report. All text fields must be nonblank and filled in. Use JSON integers for channels and counts, finite JSON numbers for measurements, and JSON booleans for observations. Units appear in field names. Complete the document by setting `schema` to `aa-wireless-qualification/1` and `status` to `COMPLETE`.

| Field | Required shape and acceptance |
| --- | --- |
| `target` | Text fields `model`, `jetpack_version`, `l4t_version`, `kernel_version`. |
| `phone` | Text `model` equal to `Samsung Galaxy A26`, and text fields `android_version`, `android_auto_version`. |
| `ap` | Text `interface`, integer `channel` equal to 36, text `regulatory_domain` and `confirmed_jurisdiction` equal to the same uppercase two-letter country code, `startup_ms` in 0–5000, and a `receipt` reference. Record the AP startup trigger and `AP-ENABLED` endpoint and confirm it holds channel 36 at 5180 MHz. The capability gate's prior timing used driver-load start as its trigger. |
| `bluez` | Text `version`, true `numeric_comparison_accepted`, `helper_bond_acknowledged`, `approval_persisted`, `approved_bond_reused`, and a `receipt` reference. The receipt establishes that explicit comparison acceptance preceded helper bond acknowledgement and persisted approval. |
| `session` | Integer `rfcomm_channel` equal to 8, true `bootstrap_completed`, `aap_tls_authenticated`, `confirmed_active`, strictly positive integers `video_frames`, `audio_writes`, `inputs_forwarded`, and a `receipt` reference. |
| `performance` | Objects `perf_30m` and `soak_2h`, each with `result` and `receipt` references, measured `ap_uptime_seconds` covering the entire active window, measured `helper_rss_peak_mb` greater than 0 and at most 32, and integer `helper_crashes` equal to 0. |
| `recovery` | Objects `receiver_restart` and `session_reconnect`, plus a `receipt` reference. Both attempts require true `confirmed_active`, `video_resumed`, `audio_resumed`, `input_resumed`, and false `fresh_pairing`. For restart, report `elapsed_ms` from the restart request to first repaint in the recovered session, at most 60000. For reconnect, time from entry into reconnecting through transport restoration and renegotiation to confirmed ACTIVE, at most 15000. Both times must be nonnegative. |
| `limitations` | A nonempty array of objects with text `claim` and `detail`. State the specific claim, its scope or missing evidence, and a relevant issue URL if available. Limitations do not waive qualification gates. |
| `provenance` | Copy the native report's provenance object. Both reports must carry the same object, including SHA-256 source/build/config digests, service definitions and digests, dependency versions and target hardware state. The hardware model must match `target.model`. `package_digest` is null and `equivalence_status` is `provisional` for this run; installed package equivalence is tracked in #191. |

Each reference is an object with exactly `path` and `sha256` strings. The path is relative to the manifest directory, and the unprefixed lowercase SHA-256 is calculated after sanitization. Use distinct nonempty regular files for all references. The AP, enrolment, session and recovery receipts should identify the evaluated source/build/config and support the corresponding reported observations.

## Per-run receipt

Each performance `receipt` is a separate JSON file with these four fields.

| Field | Required shape and acceptance |
| --- | --- |
| `generated_at_utc` | Text matching the paired native result. |
| `ap_before`, `ap_after` | Use null when the corresponding native phone Wi-Fi snapshot contains both channel and frequency. If either reading or the whole snapshot is missing, supply an object with integer `channel` equal to 36, integer `frequency_mhz` equal to 5180, text `source` equal to `target-radio` or `phone-wifi`, and text `evidence` recording the independent observation. |
| `resource_observations` | Sanitized text showing helper peak RSS sampling, crash monitoring, and a continuous AP uptime interval spanning the same active window. The native report currently leaves its helper RSS field null. |

The checker compares every available phone-side reading with channel 36 and 5180 MHz. Record fallback readings at the corresponding boundaries of the same run. Use the active radio's observed channel and frequency or a separate phone Wi-Fi status reading. Include the time, source and sanitized readings in `evidence`. Operator configuration alone cannot corroborate a missing reading, and an available contradictory reading fails even when the receipt claims channel 36.


## Performance gates

Retain the native `aa-projection-perf/4` result from each `aa-projection-perf.sh --mode wireless` run. Remove its optional raw capture pointer before export. Use the native live results for the 30m and 2h durations (or the soak chain’s equivalent second values), with complete active measurement coverage, distinct timestamps, a verified Release build, and AP settings matching the manifest. Wireless-only evidence includes cabled USB adb (`phone_usb_cabled: true`), AP session peer binding verified against the phone's wlan IPv4 before and after (`adb_bound`, `adb_bound_after`), battery/charging readings (`phone_power` before and after, recording USB power and charging state as sampled), and readable host USB readings showing the phone present with no AOA device before, during and after. The native report also supplies the thermal samples, moving-map workload and zero receiver crashes. Both runs use `strict-all-zones` thermal coverage. Wireless startup wait must be nonnegative and within the collector’s duration-dependent startup ceiling, which reserves the active window and preparation headroom within the receiver lifetime.

- Receiver RSS peak at most 250 MB, RSS growth strictly below 10%, sustained receiver CPU at most 50% of one core.
- Audio (owner decision 2026-12-12, #186; `tools/perf/aa_audio_gate.py`): lifetime max write lateness (`audio_latency_ms`) at most 300 ms (wired keeps 200 ms); zero lost audio (`audio_loss_sources` is 0: every loss component is known and zero, meaning no sink-stall dropout or unrecovered stall, no catch-up, no playout overflow, no stop discard and no trimmed frame; a proven loss fails even when another component is unknown, and an unknown component with no proven loss is BLOCKED); at most 2 playout underruns per 2 hours (`audio_playout_underruns`), pro rata over the requested stage and rounded up, so 1 for the 30m stage and 2 for the 2h soak. Every audio clause is judged from monotonic evidence: once well-formed in-window records prove a breach (loss, underruns over the allowance, lateness over 300 ms), no later missing, malformed or unknown record can turn it into BLOCKED or PASS. A capture without the gate evidence is BLOCKED, not passed.
- A/V absolute p99 at most 50 ms, absolute worst 5-second mean at most 40 ms, and valid audio coverage at least 90%. The signed soak rule permits at most one pair with absolute skew above 90 ms per 30 minutes of active measurement, using the native per-stage allowance. No pair may exceed 150 ms. The export must retain every excursion's time and signed skew.
- Same-content A/V (`av_same_content`, `aa-projection-perf/4`, #422): when phone-paced, every judged 5-second window's `av_same_content` mean must stay within ±40 ms with at least 80% of windows judged after the 10-second startup grace (`tools/qualification/results.py`).
- Record thermal state, continuous AP uptime, helper peak RSS and helper crashes for each active window.

The A/V measurements use software endpoints. Record the physical A/V, HFP-call and other release scope limits separately in the limitations register where applicable. A missed gate fails full compliance. Any owner-signed withdrawal of claims belongs in the capability/readiness decision trail.

## Diagnostics

Add `--diagnostic-timing` to `aa-wireless-receiver` or to a live
`aa-projection-perf.sh --mode wireless` stage. This opt-in logs one compact
JSON record per audio chunk (`audio_ingress`), adds `peer_timestamp_us`
to each `video_ingress`, and logs each ACK attempt (`av_ack`).
Join data ACKs with ingress using `link_session`, `message_sequence`
and role (0 for `video_ingress`). A reconnect gets a new `link_session`
even when message sequences restart. Roles are 0 for video, 1 for media audio,
2 for guidance audio and 3 for system audio. An `ack_for` value of 0 credits data
and 1 credits codec configuration. `error_code` is null on success.

Compare gaps in the phone's `peer_timestamp_us` with gaps in the
Jetson's `receiver_input_at_ns` (audio) or `observed_ns` (video).
These fields, `dispatch_ns` (when `WiredSession` stamps the message
header) and `sent_at_ns` (ACK send return) share the Jetson's monotonic
clock. The session thread stamps arrival after socket read and decryption.
A session-thread stall can therefore appear as a joint audio and video
arrival gap even while data reaches the socket. The phone's media
timestamps have their own origin, so compare deltas within a stream. A
zero timestamp can indicate that the phone did not supply one. A regular
media cadence with clustered arrivals can also come from buffering on
the phone before transmission.

The receiver's bounded media logger reports rate-limited or dropped
records. The stage exports the complete raw log set, including display
logs and any pacing JSONL. The soak chain stores these files in
`stage-<N>s-logs/`. A standalone stage prints its
`<result-stem>-<run-id>-logs/` path and links the receiver log at
`<result-stem>-receiver.log` when available. After a confirmed stop and
durable local export, the launcher removes the target run's log directory.
The logs live in the target's RAM (`/dev/shm`) during the stage. If export
fails or cleanup is unconfirmed, they stay there and hold RAM. The launcher
prints the directory and the commands to save and remove them.

Both the standalone receiver and stage launcher accept
`--audio-max-unacked N` and `--video-max-unacked N`. Each defaults
to 4 and accepts 1 through 8. Use 8 to test the largest currently
supported credit window.

## Validate the export

Keep raw captures and credentials outside the export. Review every exported file for phone identifiers, serials, hardware addresses, SSIDs, PSKs and other private data. Omit these values or use the documented redaction forms. The privacy checker detects known formats and labelled fields. Review free text and filenames before publication.

```sh
python3 -B tools/qualification/check_wireless.py docs/qualification/wireless.json
python3 -B tools/qualification/check_privacy.py docs/qualification
```

The wireless checker exits 0 on a complete passing package, 1 on pending, missing, invalid or unsafe evidence, and 2 on command-line usage errors. It checks evidence structure, integrity and recorded measurements. Hardware observations still require review of the sanitized receipts. The committed PENDING package exits 1.
