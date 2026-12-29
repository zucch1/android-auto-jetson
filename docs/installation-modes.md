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
fake owners and a simulated reboot. The two proof programs run there against
fake system tools, with each claim failing in turn. It exercises both directions, concurrent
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
and Android Auto's two proof programs into the configuration directory and
writes persistent ExecStart overrides under /etc/systemd for the system helper
and user receiver. Provisioning sets both drop-in directories to 0755 and the files to 0644 regardless of umask.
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

Three trusted root-owned executables stand alongside `mode.conf`. Provisioning
installs `retire-helper` and `retire-receiver` from `tools/mode/retire.py`.
Infotainment installs `retire-infotainment`. Each receives a random attempt
nonce and the destination mode.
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
retirement requires verified profile absence under the current BlueZ owner. The
managed helper's `refusing` baseline (#535) cannot serve here: a running helper
holds the lock, so it is always stopped during a switch.
Retirement includes cancellation or drain of output, and all pending GPU work.
Never substitute a static success hook for backend evidence on hardware.
Only the disposable host test supplies simulated owners.

**No switch has been made on a real Jetson yet, in either direction.** All three
programs exist: infotainment's `main` has `retire-infotainment` since 8f4f3cf7.
Do not start a switch outside a disposable image. If a proof is refused, the
installation stays in `switching`, where nothing starts and going back needs the
same proofs.

### What each claim rests on

The checks are the same in both directions. Both programs first require that
`mode.conf` says `switching` and that somebody holds the installation's lock
exclusively, and check it again at the end. So no Android Auto program from the
package runs or can start until the handoff. That is the fence, not a proof.
They change nothing on the machine, so a rerun starts from nothing. All tools
of a program share one 20 s budget. Anything missing, unreadable or ambiguous
is a refusal, with one reason on stderr.

| Claim | What is read |
|---|---|
| `ap-inactive` | NetworkManager lists no active connection with the hotspot's UUID, which includes one still starting or stopping. The interface from `ap.conf` exists and no radio is in AP mode (`iw`). NetworkManager has the same bus owner before and after. |
| `credentials-closed` | Nobody owns the helper's bus name, so no helper holds a lease or a password. NetworkManager keeps no connection with the hotspot's UUID, unsaved ones included. That connection is the only copy outside the helper, and each hotspot start draws a new password. No `ap.credentials.new` is left from an interrupted change. |
| `firewall-removed` | `nft` lists no `aa_receiver_ap` table in any family. |
| `bootstrap-closed` | The kernel's RFCOMM list has no socket on channel 8, the Android Auto service, in any state. A hands-free link on another channel does not matter. |
| `profile-absent` | No adapter of the current BlueZ owner offers the Android Auto UUID. The phone's own list of services does not count. BlueZ has the same bus owner before and after. |
| `streams-closed` | The session user's PipeWire (`pw-dump`) has no client and no stream of an `aa-*` program. |
| `audio-accounted` | The [run record](#the-run-record) of each receiver program that ran: `closed`, and its sound adds up. |
| `focus-retired` | The phone link is gone, so no focus message is due (§2.3): no USB device is in accessory mode, and no TCP socket is left on the projection port except in `TIME_WAIT`. A phone can stay in accessory mode after the receiver ends. Unplug it. |
| `video-input-retired` | No `video.sock` or `input.sock` exists in the kernel's socket table, listening or accepted, so nothing can be forwarded. The [run record](#the-run-record) has the number of dropped pictures and input events. |

`retire-helper --check` and `retire-receiver --check` print every claim without
a switch. Run them as root after stopping the services, before switching. They
never print a proof.

If the helper was killed, its hotspot connection normally ends with it, but the firewall
table stays, and no helper can start during `switching` to remove it. When
`ap-inactive` is clear, remove the table by hand with
`nft delete table inet aa_receiver_ap` and retry the switch.

### The run record

§2.3 wants every queued sound frame accounted for, and queued pictures and
input dropped and counted. Closed streams and sockets say nothing about that,
so each receiver program writes one small record of its last run
(`tools/RunRecord.hpp`) next to `approved-phones.json`:

- `last-run-wireless`: the packaged supervisor, over its whole life, or
  `aa-wireless-receiver --phone-id`.
- `last-run-wired`: the supervisor's wired worker, or a standalone `aa-wired-receiver`.

It says `open`, with the boot and a run number, before the first sound output
or socket opens. After the last sound output has finished and the sockets are
closed it says `closed`, with the totals.

**Sound.** All counts are in frames, over every output the run had:
`decoded + stretched = handed over + trimmed + compressed + discarded`.
Each number is counted where it happens, so a frame that got lost uncounted
breaks the sum. Packets dropped before they were decoded are counted as
packets. Up to about 2 ms that a resampler still held at the end of a stream is
in neither count. `handed over` means given to the sound server, not heard.

**Pictures and input.** The pictures the receiver dropped, and the input events
it did not send to the phone, including those still queued at the end.

**Unknown, and said so.** Some of it nobody can know afterwards. These do not
refuse, but `--check` prints `clear; unknown: ...`, and a real proof prints the
same on stderr beside its fixed line:

- the last run is still `open`, because it was killed or a sound output never
  came back. This counts only once its streams and sockets are proven closed.
- earlier runs of the same boot that left no totals. Their number is carried on
  in the record, so a later clean run does not hide them.
- a sound output that failed. What it had already taken may not have played.

**Refused.** No record at all, one that cannot be read, totals that do not add up,
or a record of an older run.

**Whom it can be trusted from.** The receiver runs as the session user, so any
program of that user can change or delete these files. That is the same boundary as
`video.sock` and `input.sock` ([resource-handoff.md](resource-handoff.md) §2.4). The
record catches accidents, not that user. The check reads it with that user's rights.

**A slow or full disk** never holds up a projection. The start waits for the disk
at most 0.25 s and then goes on, and the write finishes behind it. A run also puts
its number in `$XDG_RUNTIME_DIR/aa-last-run-*`, which is memory. When the disk
took nothing, that number does not match the older record, and the proof
refuses. That file ends with the login or the boot: after a reboot an older
record is taken as it is, and the run the disk never took stays unmentioned.
At the end the program waits up to 10 s for the disk, the supervised wired worker
0.2 s, because the supervisor kills it after 0.75 s. A worker cut off this way stays `open`.

**Run `--check` before every switch.** A refusal here cannot be put right during
`switching`, because no receiver can start to write a new record. On an
installation where no receiver has run yet, start it once and stop it first.

### What retire-infotainment must prove

This program is infotainment's: `tools/mode/retire-infotainment` in its repository, with
its preflight and the refusals that need a reboot in its `docs/retirement.md`. The owner
installs it as root; provisioning here does not. It gets the same call, limits and exact
output rule as the other two, and must check the same fence. In both directions it proves
that infotainment, too, has let go. Its own process having ended proves nothing.

| Claim | What it must show | How |
|---|---|---|
| `adapter-quiet` | No discovery, pairing or connection attempt of infotainment is running, and the adapter is neither discoverable nor pairable. | `Discovering`, `Discoverable` and `Pairable` of every `org.bluez.Adapter1`, under one BlueZ owner before and after. BlueZ does not list pending pairings or connection attempts: infotainment has to record that it ended its own. |
| `agent-absent` | Infotainment has no BlueZ agent registered. | BlueZ offers no list of agents. Either infotainment records a successful `UnregisterAgent` for the current BlueZ owner, or the bus connection that registered it is recorded and `NameHasOwner` says it is gone. |
| `uplink-retired` | Infotainment's Wi-Fi connection is down, nothing is activating, and it will not come back by itself. | NetworkManager under one owner before and after: no active or activating connection on the hotspot's interface, and the device's `Autoconnect` off. |
| `output-drained` | Everything infotainment sent to the sound output was played or cancelled, and its streams are closed. | A record of the drain or cancel result with its totals, written before the streams close, plus no infotainment client or stream in the session's PipeWire. |
| `gpu-retired` | Its decoder and all submitted GPU work finished, and buffers it got from Android Auto are released. | A record written after the decoder is closed and the last GPU fence has signalled, plus no process with the decoder or GPU device open for it. |

A record must name the boot, the run it belongs to and the bus owner it was
made under. An open, old or missing record is a refusal. Infotainment must also
keep its own services from starting work until `mode.conf` names a mode again,
because the Android Auto lock does not cover them.

### Switching

Run as root on a provisioned test image with those owners available.

```sh
set -e
mode=/etc/android-auto-receiver/mode.py
/etc/android-auto-receiver/retire-helper --check
/etc/android-auto-receiver/retire-receiver --check
/etc/android-auto-receiver/retire-infotainment --check
/usr/bin/python3 -I "$mode" switch --test-managed-mode managed org.example.Infotainment
/usr/bin/python3 -I "$mode" launch --test-managed-mode wired
/usr/bin/python3 -I "$mode" switch --test-managed-mode standalone
```

Any missing, ambiguous, stale or failed proof leaves `switching` visible.
Correct the cause and retry the desired switch. Every retry collects all
proofs afresh. Returning to standalone permits mixed binary versions. Leave
the overrides in place during rollback and keep the usual receiver digest
provisioning and helper restart procedure.
