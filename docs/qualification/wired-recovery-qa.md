# Wired reconnect and recovery live QA (phase B)

Phase A uses `ctest -R wired_recovery` (the logic-level recovery matrix over
`aa::app::WiredSession`) and host module verification.
This document is the **phase-B procedure**: it drives the REAL approved phone and
the on-target wired receiver through the plan's recovery scenarios and records
per-scenario recovery time and retry counts.

> Phase B is owner/orchestrator-controlled. Historical device-readiness
> observations are not current device observations. No live recovery or soak
> claim is made by host tests.

## Scenario matrix (plan §31)

| Scenario | Stimulus | Phase-A logic (ctest `wired_recovery`) | Phase-B harness scenario |
| --- | --- | --- | --- |
| USB unplug/replug | sysfs `unbind`/`bind` on the phone's USB device on the port | `WiredRecoveryUnplugReplug.*` (link loss + fresh transport; 5 s bound + fail-closed) | `usb_unplug_replug` |
| Receiver restart | bounce the receiver process | `WiredRecoveryReceiverRestart.*` (no stale trust/session; re-admit) | `receiver_restart` |
| Dummy consumer restart | bounce the display process | `WiredRecoveryConsumerRestart.*` (degrade/recover; media path resumes) | `consumer_restart` |
| Malformed input | malformed AAP frame | `WiredRecoveryMalformed.*` (`transport_malformed_frame`/`transport_io`, no delivery) | `malformed_input` (N/A: host-covered, no shell injector) |
| Unknown phone | second unapproved device | `WiredRecoveryUnknownPhone.*` (synthetic identity fails closed) | `unknown_phone` (without a second device: the approved phone, left off a copy of the approved list) |
| Phone lock/unlock + AA restart | ADB keyevent / `am force-stop` | `WiredRecoveryPhoneLockUnlock.*` (degrade/recover + link restart) | `phone_lock_unlock`, `phone_aa_restart` |
| Android Auto dies on the phone | `am force-stop` while projecting | `WiredRecoverySilentPhone.*` (silent, slow and blocked phone over the real USB endpoint) | `phone_aa_restart` |

## Prerequisites (once per target)

1. Task-29 udev policy installed, by the Debian package or by
   `sudo -n bash tools/usb-policy/install.sh`
   (verify installation at run time; historical installation state is not proof).
2. Approved phone on the qualified port (default `1-2.1`), phone mode before the
   AOA switch, and the approved-phone trust store loaded (task 27).
3. Display connected (DP-1/HDMI-A-1 `connected`) and a PipeWire output sink.
4. An on-target `aa-wired-receiver` binary (built natively on ARM64 via
   `host-release` or installed from the ARM64 Debian package; see
   `docs/qualification/wired-live-qa.md` and `docs/debian-package.md`).
5. Passwordless `sudo` for the sysfs `unbind`/`bind` step and an authorized ADB.
6. The phone actively projecting video and playing audio during the run: the
   media PASS gates observe real delivery (painted frames, a successful audio
   pump, a delivered input event) and cannot be satisfied by an idle session.

## One documented command sequence

From the development checkout (bounded ssh, fail-closed), first create a private,
durable evidence directory outside disposable worktrees. Use its absolute path
as `CAPTURE_DIR`. Retain sanitized results and command logs there with SHA-256
hashes. Set `AA_TARGET_PHONE_STORE` to the absolute path of the approved-phone
store on the Jetson. Set `AA_DISPLAY` (default `:1`) and `AA_XAUTHORITY` to the
target's desktop session.

`--out` is required, including for readiness-only runs. A bare invocation exits
with usage status 2 and never writes a default result under `/tmp`.

```bash
tools/wired-qa/run-wired-recovery-qa.sh --readiness-only \
    --out "$CAPTURE_DIR/task-31-readiness.json"

tools/wired-qa/run-wired-recovery-qa.sh \
    --receiver /opt/aa/aa-wired-receiver \
    --display  /opt/aa/aa-dummy-display \
    --store    "${AA_TARGET_PHONE_STORE:?set the approved-phone store path on the Jetson}" \
    --out      "$CAPTURE_DIR/task-31-wired-recovery.json"
```

The receiver allows 30 seconds from link loss to active projection by default.
Set `aa-wired-receiver --reconnect-ms N` (1–120000 ms) to change that window.
It retries while the selected device is absent. If the device is already in
a supported AOA mode on replug or receiver restart, it issues a targeted USB
reset. A phone that entered accessory mode less than about 10 seconds earlier
ignores that reset and stays in accessory mode (#505). The receiver then resets
it again every 3 seconds, at most 5 times per loss or startup, so the last reset
comes about 12 seconds after the first. Each reset logs `aoa_reset` with status
`issued` and then its result. Startup gives up 5 seconds after the last
reset: about 17 seconds for a phone that never leaves accessory mode, 5 seconds
for one that was unplugged. A reconnect waits in one-second slices until its
window ends. The packaged supervisor's 5-second window fits two resets; its
next wired worker then starts with a full set. The libusb reset call is
synchronous. The AOA IDs and accessory strings alone cannot identify the
approved phone. Admission requires a fresh phone-mode snapshot,
AOA switch and lookup of the full wired identity. If the phone never returns
to phone mode, the window expires without projection.

When Android Auto dies on the phone, the USB device stays in accessory mode and
the bus looks healthy. An active USB session therefore pings the phone every
500 ms. Once the phone has answered a ping, 1.5 s in which nothing at all
arrives from it ends the link as `transport_peer_silent`, also while a write is
blocked because the dead app no longer reads. Any received byte counts as life,
and time in which the receiver itself was not listening does not count. The
standalone receiver then reconnects as after a link loss, including the USB
resets. A managed worker ends, and the supervisor can start another. The
receiver's `stopping` record gives the longest wait for a ping answer in the
run as `slowest_ping_ms` (`-1`: none was answered); compare it with 1500 ms.

The harness exits non-zero with a `BLOCKED` or `FAILED` result (`blocked_on`)
whenever a prerequisite is unmet or a scenario does not recover within its limit:
`BUDGET_MS` (default 5000 ms), or `RESTART_BUDGET_MS` (default 10000 ms) for
`receiver_restart`, `consumer_restart` and `phone_aa_restart`. The owner set the
longer limit on 2026-12-25: these three recover, but the phone needs most of the
time to re-enumerate and start Android Auto. Exit 0 requires the disturbance itself to have
been OBSERVED (a state/flow dip - a stimulus that disturbs nothing records
`BLOCKED`, never `PASS`), the D-Bus projection contract to be re-observed after
it, AND real media delivery evidence after each recovery (see Observables).
The sysfs `unbind`/`bind` step is bounded and reversible; the phone returns to
normal operation.

## Observables recorded (fed into the task-31 receipt)

- `recovery_ms` per scenario: invoking-host monotonic time from dispatch of the
  FIRST disruptive command (or admission attempt) to COMPLETE terminal evidence,
  sampled after the last required probe is validated. Recovery requires
  projection plus every scenario-specific predicate and all three media
  conjuncts below. Rejection requires exit 3 plus retrieved, validated second-
  attempt attribution/port and no `ready`/`active`. Remote timestamps cannot
  backdate observation. All six executable scenarios share one absolute
  deadline: integer nanoseconds must satisfy `0 <= elapsed < limit * 1000000`, with
  `budget_ms` or, for the three restarts, `restart_budget_ms` as the limit. Exactly
  the limit FAILS; `BUDGET_MS` must be in `1..5000`, `RESTART_BUDGET_MS` in `1..10000`.
- `elapsed_ms`: elapsed scenario observation time, including partial evidence;
  `recovery_ms` stays null without complete terminal evidence. Complete-but-late
  evidence has numeric `recovery_ms` but is FAILED `recovery_exceeded_budget`.
  Pre-stimulus BLOCKED rows have neither timing claim. Clock errors fail closed.
- `wall_ms`: harness entry through completed cleanup, sampled before JSON
  serialization. Setup, reporting and independent safety-timeout cleanup are
  not acceptance evidence; overall wall time can exceed five seconds without
  invalidating a timely complete observation. The test runner also retains
  subprocess wall time through exit.
- `retries` per scenario: the receiver's reconnect-attempt counter as the
  PER-DISTURBANCE delta (counter after the disturbance minus the counter at
  it), not the run-cumulative maximum.
- `evidence` per scenario: what was actually OBSERVED to earn the status. A
  recovery `PASS` requires the disturbance to have been observed (a state/flow
  dip; unobservable stimuli record `BLOCKED` `dip_unobserved`, never `PASS`),
  session re-activation (the receiver's `active` event), and real media delivery
  after recovery - all three classes:
  - **painted frames**: `frames_painted` (new pictures only, not repaints of
    the last one) growth with `render_ok` from the
    shipped dummy display's test-only status channel (`video_sent` alone only
    proves units crossed the channel, not that anything painted);
    all five media-recovery scenarios require a successfully probed, nonnegative
    integer baseline before disturbance. Missing/empty/malformed status or a
    failed probe records `FAILED` `frames_baseline_unavailable`, with
    `frames_painted_baseline: null` (never a fallback `0`) and no recovery-time
    claim. A parsed `0` is valid. Every scenario then takes the baseline again
    after the disturbance, because playback goes on until it; consumer restart
    takes it from the new display process. Post-recovery status must come from a successful
    probe and contain an integer counter strictly greater than that baseline,
    greater than zero, with JSON boolean `render_ok: true`; unchanged counters,
    negative values, numeric prefixes, and non-integer values cannot pass;
  - **successful audio pump**: an `audio_write_completed` record with a playback
    time (`presented_ns`) that lies after the disturbance and has already passed, or BOTH `audio_chunks` and `media_timing` records
    in the post-disturbance byte window. The current receiver emits
    `audio_chunks` only after a successful pump writes frames; timing alone
    can also appear at final flush after a failed pump and cannot pass;
  - **delivered input**: an `input_forwarded` record with `"ok":"true"` - the
    bare event is not proof (`"ok":"false"` means the send failed).

  Each scenario starts after 12 s of undisturbed projection (`SETTLE_MS`). For
  about 10 s after it enters accessory mode, Android ignores a brief USB
  disconnect (#505), so an earlier disturbance would measure that phone state.
  The wait is outside the recovery budget.

  Locking the phone does not have to interrupt projection. When the receiver
  reports no dip, `phone_lock_unlock` passes with `phone_slept+frames+pump+input`:
  the phone itself reported its screen off (`screenState` in `dumpsys window policy`), and pictures, sound
  and input were delivered after the unlock. A phone whose screen
  never went off is `BLOCKED`. The script cannot pass a secure lock screen, so on
  such a phone this covers screen off and on.

  `GetState=projecting` with no media is NON-PASS
  (`no_media_evidence_after_recovery`). `unknown_phone` likewise requires an
  OBSERVED admission rejection (transport_unauthorized_peer /
  session_unknown_phone / code 302 / connect failure); a quiet log records
  `BLOCKED` `rejection_unobserved`, not a vacuous fail-closed `PASS`.

  With no second device attached, the approved phone stands in for an unknown
  one. The script stops the receiver, returns the phone to its own USB mode, and
  runs one attempt with a private copy of the approved list in which only this
  phone's serial differs. The receiver must refuse it. The same phone must then
  project again with the real list; the row passes with
  `attributed_rejection+approved_control`. This needs `--store`, never writes the
  real list, and does not cover two phones attached at the same time.
- Scenario `status`: `PASS` (recovered within budget with full evidence),
  `FAILED` (did not recover, partially recovered, or media evidence missing),
  `BLOCKED` (prerequisite missing or the claim is unobservable), or `N/A`.
- Subset runs: `--only` writes `"only"` and `"subset": true` into the JSON and
  the verdict text names the subset - a subset `PASS` is never mistakable for a
  full-matrix `PASS`.

## Named limitations

- **No internal supervisor restart loop in standalone `aa-wired-receiver`**:
  `tools/wired-receiver` relinks on its session thread, while packaged service
  restart is provided by systemd (`aa-receiver.service` runs the supervising
  `aa-wireless-receiver`, see `docs/debian-package.md`). A standalone
  `receiver_restart` cycle (kill `aa-wired-receiver`, come back, re-project)
  requires the harness/operator or systemd to restart the process — the harness
  fails closed and never masks a failure.
- **One disturbance per scenario**: the unplug/replug, phone Android Auto
  restart and phone lock/unlock cases each exercise one relink cycle.
  The receiver may make several link-open attempts during that cycle.
- **Telemetry evidence coverage**: the current host-side matrix has 20 cases;
  the original six capture-asserting cases include the
  redacted diagnostics capture (the unplug_replug recovery pair
  `FreshTransportRecoversToActiveWithinWiredBudget` and
  `ReconnectFreshCipherRequiresFullHandshake`, `DegradeThenRecover...KeepsRouting`,
  `RecoverAfterRevokeFailsClosedWithTelemetry`,
  `UnknownOnReconnectFailsClosedWithTelemetry`, and
  `LockUnlockAndPhoneSideRestartRecover`); the `receiver_restart`, `malformed`
  and `real_clock` families assert behavior and counters only. No per-case
  telemetry-assertion claim is made for those families.
- **5 s budget honesty**: the budget is asserted EXACTLY only on the
  deterministic fake clock (recover-to-active inside the bound; fail-closed
  typed `timeout` at exactly 5000 ms). The real-clock case
  (`RecoveryCompletesBoundedWorkOnSteadyClock`) is a self-measured wall-clock
  smoke ceiling and does NOT certify the budget. The harness ENFORCES its own
  host-monotonic terminal-observation deadline on every PASS (expiry records
  `FAILED` `recovery_exceeded_budget`, never PASS). Projection alone is partial
  evidence. Probe windows, including `EVIDENCE_WAIT_MS`, can shorten but never
  extend that absolute deadline. This locally tested harness behavior is not
  a claim of live device acceptance.
- **Harness rejection-parsing fixture boundary**: handwritten hermetic
  rejection records in the harness test suite verify parser behavior rather
  than full live receiver child-process execution; full live rejection still
  requires a real second unapproved phone on target.

## Budget caveats carried from task 9 (do NOT claim)

Task 9 is reduced-scope (owner-signed): the decode p95 latency budget
(<=33 ms at 1280x720@30) and the software H.264 fallback qualification are
**withdrawn**. Phase B must not claim them. A/V-sync and audio-latency budgets
are measured in task 32.

## Privacy

Device serials/MACs/IPs must not enter committed content or the receipt. The
harness exports a host hash and pseudonymous identity/port evidence. Keep raw
captures private, sanitize exported logs, and retain the sanitized evidence in a
mode-0700 durable directory outside disposable worktrees with a SHA-256 manifest.
The harness keeps its live logs in `/dev/shm` on the target, where a disk stall
cannot delay them; copy them out before a reboot and delete them there.
Do not bind receipts solely to `/tmp`: missing historical bytes must be disclosed
as unavailable, not replaced by their recorded hashes. Local harness coverage,
integrated receiver-boundary coverage, and live/soak acceptance are separate.
