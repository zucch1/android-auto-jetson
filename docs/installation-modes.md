# Installation mode (resource handoff row 2, #269)

Standalone remains the default. Existing installs, commands and clients need no
changes. The helper, supervisor, wired receiver (including its supervised
entry point) and reference display check before opening any backend. Wired
enrolment is unchanged. Receiver `1.15.0` introduced `resources.mode=standalone`
in `GetExtendedCapabilities` (older clients still see at most 16 base keys) and
helper `1.7.0` added the startup installation check without adding RPCs; later
managed-mode rows (`1.16.0`–`1.22.0` on the receiver and `1.8.0`–`1.9.0` on the
helper) added the grant, session, screen-gate, Wi-Fi, Bluetooth, and sleep RPCs
documented in [INTEGRATION-CONTRACT.md](INTEGRATION-CONTRACT.md). Only the
wireless receiver uses the helper binding. The launcher checks files offline, so
a compatibility probe cannot claim the one permitted connection.

**There is no production managed projection in this release.** Although rows
3–7 and 9 have landed for host/test verification (exercised with
`tools/test-grantor`), a packaged managed test start still verifies the
installation and exits successfully without a listener, agent, profile,
pairing, audio sink or device access until row 10 enables production managed
startup. The reference display refuses. Keep real hardware in standalone. A row
2 host run needs no row 3 grantor. Screen and input managed checks use the test
grantor and synthetic audio continuity observations; production speaker
continuity waits on row 8. Do not enable standalone playout for that check.

## Host exercise

Build the `aa_mode_admission` target and run `ctest -R '^installation_mode$'`
in the host build directory. The test uses a private installation tree,
fake owners and a simulated reboot. It exercises both directions, concurrent
admission, partial replies, interrupted publication between states, rollback
and replacement of each executable. It neither changes units nor grants
hardware access.

## Test installations only

The deployment boundary covers the two packaged units and their children.
Use a dedicated test image with no other launchers, local unit overrides or
unmanaged copies of old binaries. An old executable invoked by hand outside
the boundary cannot enforce a new policy. Do not run package operations
concurrently with provisioning or handoff.

The root-owned directory `/etc/android-auto-receiver` must be readable and
searchable by the session user (0755). Keep the existing secrets private.
`mode.conf` is a single-link root-owned regular file, mode 0644, at most
512 bytes. No symlinks or group/other-writable components. Exact ASCII contents
with a final newline are `standalone`, `switching`, or two lines, `managed`
then `consumer=org.example.Infotainment` with the actual well-known bus name.
Before provisioning, absence means standalone. After provisioning a missing
record blocks startup. Never edit or remove it to recover.

With AA stopped on the test image, provision once as root from the installed
package. The package pins SHA-256 for the final helper and both receiver
executables. The following command verifies the set, copies the launcher
into the configuration directory and writes persistent ExecStart overrides
under /etc/systemd for the system helper and user receiver. Provisioning sets
both drop-in directories to 0755 and the files to 0644 regardless of umask.
Provisioning and switching require all directories on the user override path
to be readable and searchable by every permission class. They reject extended
POSIX access ACLs on that path because a named entry could deny the session
user access even when the mode bits look correct.

```sh
/usr/bin/python3 -I /usr/lib/android-auto-receiver/mode.py provision --test-managed-mode
```

Reboot the test image before switching. This loads the overrides into both
managers and retires pre-provisioning processes. The boot check is a deployment
fence only. It proves no resource clean. Confirm both units use the overrides.
They survive downgrade because dpkg owns neither the copies nor the overrides.
The launcher holds a shared lock across exec even for an old standalone
binary. In managed tests it checks all three hashes before executing the
selected file by descriptor. The binary rechecks the mode and passes its own
running image for verification. A rollback or partial upgrade fails closed.
Return to standalone before re-provisioning a different set.

## Proof and recovery

Quiesce the services and the display before an offline handoff. Running
processes retain a shared lock on the configuration directory and a switch
returns busy without changing state. Under the exclusive lock the switch
publishes `switching` by file fsync, rename and directory fsync. From then on
normal startup is refused even if the switch process dies. Only the retirement
hooks run. They must fence further work until handoff and provide fresh proof
for the outgoing installation. Service exit, elapsed time and reboot are never
proof.

The test image supplies three trusted root-owned executables alongside
`mode.conf`. Each receives a random attempt nonce and the destination mode.
It must exit zero within 30 seconds and return exactly one newline-terminated
line, with NONCE replaced by its first argument.

```text
retire-helper        NONCE helper ap-inactive credentials-closed firewall-removed bootstrap-closed profile-absent
retire-receiver      NONCE receiver streams-closed audio-accounted focus-retired video-input-retired
retire-infotainment  NONCE infotainment adapter-quiet agent-absent uplink-retired output-drained gpu-retired
```

The first column names the executable and is excluded from stdout. Apply §2.3
of the resource handoff design. In particular AP inactivity includes no pending
acquire under the pinned owner, quarantine blocks proof, and Bluetooth
retirement requires either the managed helper's `refusing` baseline (no
connection held and refusing per connection, #535) or verified profile absence
under the current owner (standalone or stopped helper).
Retirement includes cancellation or drain of output, and all pending GPU work.
Never substitute a static success hook for backend evidence on hardware.
Only the disposable host test supplies simulated owners. Real proof adapters
are pending the later resource rows and infotainment integration.

Run as root on a provisioned test image with those owners available.

```sh
set -e
mode=/etc/android-auto-receiver/mode.py
/usr/bin/python3 -I "$mode" switch --test-managed-mode managed org.example.Infotainment
/usr/bin/python3 -I "$mode" launch --test-managed-mode wired
/usr/bin/python3 -I "$mode" switch --test-managed-mode standalone
```

Any missing, ambiguous, stale or failed proof leaves `switching` visible.
Correct the cause and retry the desired switch. Every retry collects all
proofs afresh. Returning to standalone permits mixed binary versions. Leave
the overrides in place during rollback and keep the usual receiver digest
provisioning and helper restart procedure.
