# Qualification evidence export contracts (wired & wireless)

These offline, stdlib-only tools validate wired (`check_wired.py`, task 33) and
wireless (`check_wireless.py`, #187, see `docs/qualification/wireless.md`)
qualification evidence packages plus shared privacy rules (`check_privacy.py`).
They **do not perform qualification** or change canonical evidence; live runs
still require actual target acceptance. The fixture generator under
`tests/qualification/` produces synthetic test data only. Never publish its
output as `docs/qualification/wired.json` or `docs/qualification/wireless.json`.

```sh
python3 -B tools/qualification/check_wired.py PACKAGE/wired.json
python3 -B tools/qualification/check_wireless.py PACKAGE/wireless.json
python3 -B tools/qualification/check_privacy.py PACKAGE
python3 -B -m unittest discover -s tests/qualification -v
```

Both tools exit 0 on their stated checks passing, 1 on invalid/missing/unreadable
evidence, and 2 on CLI usage errors. Diagnostics deliberately withhold filenames,
matched text and JSON values, so rejection cannot leak the detected material.
Use a dedicated export directory: privacy validation scans **every file** below
the manifest's directory, including unreferenced files. Do not point it at a
repository or private raw-log directory.

## The installed package

[The runbook](../../docs/qualification/installed-runbook.md) qualifies the installed package on the Jetson.
`installed_probe.py` only reads: it records what is installed and running, and prints the repair command for
anything wrong. `check_installed.py` judges the files of a session, writes
`docs/qualification/installed.json` when every step passes, and judges that receipt again for the readiness gate.
Its soaks must come from the proven build tree, so their results need the `sha256` that the collector now
records for each launched program, and the `provenance.json` that `check_installed.py prove` writes.

## Manifest `aa-wired-qualification/1`

All fields below are required. Unknown top-level fields and unknown version /
topology fields fail. JSON duplicate keys and non-finite numbers fail. Types are
not coerced; booleans cannot stand in for numbers. Text must be nonblank, not
`unknown`, `pending`, `tbd` or `n/a` (case-insensitive).

| Field | Required content |
| --- | --- |
| `schema` | exactly `aa-wired-qualification/1` |
| `target` | text `model`, `jetpack_version`, `l4t_version`, `kernel_version` |
| `phone` | text `model`, `android_version`, `android_auto_version`; no device identity |
| `usb_topology` | text `controller`, `port`, `hub`, `cable`; use `direct` if no hub |
| `session_trace`, `redacted_log` | artifact references to nonempty sanitized text evidence |
| `task30`, `task31` | artifact references to native live harness result JSON |
| `perf_30m`, `soak_2h` | separate artifact references to native task32 result JSON |
| `limitations` | nonempty array of nonblank strings |
| `provenance` | task32-style deployment provenance described below |

Every artifact reference has exactly `path` (relative to the manifest directory)
and `sha256` (lowercase, unprefixed 64-hex digest of retained bytes). Files must
exist, be nonempty regular files, remain inside the package, and match the hash.
Absolute paths, `..`, symlinks and special files fail. Results must use four
distinct files; performance runs must have distinct generation timestamps.
Sanitize before hashing. Keep the original raw captures privately outside the
export; remove the optional `capture` pointer from sanitized task32 results so
private raw paths are not exported. Never invent missing historical bytes.

## Native result semantics

- Task30 requires its exact task/phase, PASS, no blocker, all four boolean
  observables true, and startup timing in 0..15000 ms (current harness ceiling).
  Both task30 and task31 ports must equal the manifest topology port.
- Task31 requires the exact live phase/task, full matrix (not a subset), no
  blocker, all six executable scenarios exactly once, PASS with their native
  observation tokens, nonnegative recovery strictly below the recorded budget
  (`budget_ms` 1..5000; `restart_budget_ms` 1..10000 for the receiver, display and
  Android Auto restarts), elapsed time at least recovery time, nonnegative
  integer retries and frame baseline for media recovery. Unknown-phone rejection
  requires `attributed_rejection`; its native retry count may be null.
  `malformed_input` must be the explicit host-covered N/A row from the runbook;
  this does not claim a live malformed-input injection. Blocked/reduced-scope
  matrices are not accepted by version 1; owner-signoff support is not inferred.
- Task32 requires the exact task `32. Measure wired performance and two-hour soak`,
  accepts `aa-projection-perf/2`, `/3` or `/4` (wireless needs `/3` or `/4`),
  validates against that version's perf schema, then independently
  checks live/COMPLETE_LIVE, PASS, empty gaps/violations/invalid telemetry, zero
  crashes, complete observed **and active** windows >=1800 / >=7200 seconds,
  positive media counters, connected/surviving display, orderly collector stop,
  no early exit/terminal/projection error, and startup wait `<= 60` seconds on
  wired (on wireless, bounded by `max_wireless_startup_timeout_seconds(seconds)`
  in `tools/qualification/results.py`; the collector defaults to `120` s).
  RSS <=250 MB, sustained CPU <=50% one core, and RSS growth <10% are
  recomputed from metric values, not metric labels:
  - **v2 (wired):** A/V max <=50 ms, audio latency <=200 ms.
  - **v3/v4 (wired & wireless):** signed A/V (`av_window_mean_abs_ms <= 40`,
    `av_p99_abs_ms <= 50`, `av_excursions <= floor(active/1800)`,
    `av_hard_cap_pairs == 0`, `av_coverage_pct >= 90`), moving-map workload,
    `cleanup_failures == []`, and `concurrent_builds == []`; v4 additionally
    enforces `av_same_content` (`<= 40 ms` per judged 5 s window with `>= 80%`
    judged after startup when phone-paced, #422).
  - **Audio gate:** wired keeps audio latency `<= 200 ms`; wireless enforces
    `audio_latency_ms <= 300 ms`, `audio_loss_sources == 0` (every loss
    component known and zero), and `audio_playout_underruns <= ceil(2*s/7200)`
    (#186, #417).
  Gate flags, units, operators and per-metric budgets cannot weaken those limits.
  Helper RSS must be null/NOT_REQUIRED. Decode, frame-drop, IPC, RSS/CPU and
  thermal informational measurements must be numeric; thermal zones must be
  recorded. This does not reintroduce the withdrawn decode-p95 budget.
- After the raw `capture` pointer is stripped, task33 itself calls the shared
  `parse_coverage` and `coverage_gaps` boundaries. `measurement_coverage` must
  satisfy `active-window-coverage/1`: the window duration must equal active
  seconds, sampling/RSS/thermal must span the window with every resource sample
  valid, CPU must measure every adjacent interval with a valid baseline, and
  consumption/matched-IPC/decode evidence must cover both edges with no gap
  greater than 10 seconds (exactly 10 seconds passes). Counts, expected/missing
  relationships, bounds, bytes and retained quantile counts are independently
  parsed; booleans, missing coverage and contradictory summaries reject even
  when labels say PASS and the changed result is rehashed. Decode frames and
  decode/IPC rates must agree with coverage counts/bytes/durations; thermal peak
  must agree with the recorded zone peaks. Historical v1 results cannot qualify.
  Summaries establish contract consistency, not measurement authenticity.
- All runs use `strict-all-zones` thermal coverage. Historical Nano-exception
  reports are rejected with a retirement diagnostic (#404).
- Provenance requires SHA256 source/build/configuration digests, nonempty
  service definitions (name + digest), dependency versions, target hardware
  state, **`package_digest: null` and `equivalence_status: "provisional"`**.
  Both performance results must match the manifest provenance exactly.
  Release-package equivalence remains task43's responsibility.

## Privacy scope and limitations

Export files are limited to UTF-8 `.json`, `.jsonl`, `.ndjson`, `.txt`, `.log`,
and `.md`. Capture/credential filenames, opaque files, symlinks, binary data,
common pcap/H264 magic, capture schema markers, private-key/certificate blocks,
authorization material, credential-bearing URLs, MACs, coordinate pairs and
named USB serial/identity/location/credential assignments are rejected.
JSON escapes are decoded before scanning JSON documents/lines. Recognized
sanitized assignment values are `[REDACTED]`, `redacted`, `null`, native `id-`
pseudonyms followed by exactly 16 lowercase hex characters, and `sha256:` followed
by 16..64 lowercase hex characters. The entire value must match, including inside
quotes; a safe prefix followed by additional text is rejected. Unquoted text
assignments extend to the end of the line; put separate fields on separate lines.

This is a conservative known-pattern gate, **not universal secret detection**.
Unlabelled identifiers, novel encodings, arbitrary prose secrets and renamed
textual captures may evade patterns. Hashes bind bytes, not truth or authenticity;
the checker cannot prove a run occurred, distinguish fabricated measurements,
or prove two independently recorded runs from timestamps alone. Manual privacy
review and source evidence review remain mandatory. Static checks do not replay
private captures, remeasure hardware, or prove log/result correspondence.
Record completion-endpoint limitations (not photon/speaker observations),
withdrawn decode/fallback claims, host-only malformed-input coverage, and any
other actual limitations honestly in the package. A list's existence is checked,
not the factual completeness of its prose.

## CTest integration

The host-only `wired_qualification_1` to `wired_qualification_6` tests run this
offline suite from CTest in six shards, each with a 180-second timeout
(`ctest -R wired_qualification`). No target access, network, C++ rebuild or live evidence is
needed for this test. It does not certify a real qualification package.
`synthetic_capture.py` constructs complete live-shaped v2 samples and endpoint
blocks for both windows; `fixture.py` passes those inputs through the real
reporter without relabeling offline results or patching verdicts. Decode p95 is
100 ms and remains informational. `test_coverage.py`, `test_v3.py`, `test_wireless.py`, and
`test_thermal_policy.py` exercise independent sanitized-summary rejection, v3/v4
signed and same-content A/V rules, wireless evidence validation (including the
`PENDING` `docs/qualification/wireless.json` template and privacy check on
`docs/qualification/`), and thermal-policy retirement in addition to the wired
and privacy tests. Live runs use `aa-projection-perf/4` as the default schema
while v2/v3 fixtures remain tested for historical result validation. Actual
30-minute and two-hour hardware acceptance remains outstanding.
