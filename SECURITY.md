# Security policy and threat model

## Supported versions and reporting

None yet. This project is in pre-release development and has no tagged
releases. It has no Google Android Auto
certification or official SDK status. The implementation uses a
reverse-engineered protocol, so undocumented behavior, phone updates or
protocol changes can break compatibility and invalidate assumptions about
message handling. Report undisclosed vulnerabilities
privately through GitHub Security Advisories or contact the maintainer
(`@zucch1`) through GitHub; do not open public issues for undisclosed
vulnerabilities. Acknowledgement is best effort within seven days.

## Secrets policy

- Never commit secrets: no tokens, no production private keys, no phone
  identifiers or captures, no SSH material.
- Protocol credentials shipped for compatibility (for example a public
  reference head-unit credential) must be labeled public and accompanied by
  documentation of their exposure and scope.
- Local planning, evidence, and sysroot content (`.omo/`, `.local/`) stays
  untracked by design; see `.gitignore`.

## TLS and credentials

Live Android Auto projection uses TLS 1.2 with ECDHE-RSA AES-GCM by default.
The build option `AA_TLS_ALLOW_STATIC_RSA_COMPATIBILITY` adds static-RSA suites
for older peers. A connection that negotiates one of those suites loses forward
secrecy. Inbound AAP frames must be encrypted once TLS is active. The real-phone
compatibility policy uses TLS for encryption and relies on transport-bound
approval to admit the phone. Verified peer-certificate mode is available in
host tests. The generic TCP/TLS test adapter uses numeric IP endpoints and
defaults to a 100-second receive idle deadline.

The operator supplies `HU_KEY_PATH`, a certificate and matching unencrypted key
in a single regular PEM file owned by the receiver UID, with mode `0600` and
one hard link. The loader rejects a final-component symlink, bounds the read,
cleanses the temporary PEM buffer and rejects weak keys and signatures (112-bit
floor, plus rejection of SHA-1 and MD5 signatures). Expired HU certificates log
a warning and remain loadable per the owner's L6 decision. The operator
controls the parent directories and provisions and rotates the credential. The package
supplies no credential or fallback. See [TLS credential handling](docs/tls-credentials.md).

**Historical exposure (#89 M6).** The previously published public
compatibility HU credential was removed from the source tree and distribution,
but its private key remains in reachable Git history. Treat that credential as
exposed and replace it wherever it is still in use. The current tree has no
credential exception. The scanner can permit PEM armor for one labeled
public reference under `third_party/compat-credentials/` when both the exact
repository-relative path and SHA-256 match. The removed credential's digests
remain denied even if pinned as a reference. The owner confirmed on 2026-12-22
that Git history is not rewritten for v1.0. The counsel question and cleanup of
old local copies stay open before a release or tag
([#194](https://github.com/zucch1/android-auto-jetson/issues/194)). See the
[credential disposition](third_party/compat-credentials/README.md).

## Phone trust and local authorization

The approved-phone store contains raw identifiers. Its default location is
`$XDG_STATE_HOME/android-auto-receiver/approved-phones.json`, falling back to
`$HOME/.local/state/android-auto-receiver/approved-phones.json`. It uses an
owner-private directory and file, symlink-resistant directory traversal,
bounded schema validation and durable replacement. The trust store is
plaintext on disk. Store summaries use redacted labels. Consumer preferences
and runtime knobs (`video-settings`, `display-description`, `day-night`,
`runtime-settings`) live under the same state directory and use parent-directory
anchored, `O_NOFOLLOW`, `0600` atomic replacement; `runtime-settings` is
allowlisted to media and recovery knobs and excludes paths, sockets, phone IDs,
ports and Wi-Fi credentials.

Wired admission compares the approved USB descriptor identity. A serial-backed
approval can reconnect on another port. The trust-store API supports an explicit
port-only grant for a USB descriptor tuple on a single port. Production enrolment
rejects serial-less candidates, and the managed wired worker requires a USB
serial on approved records. USB descriptors can be spoofed by someone with
physical access. Wireless enrolment binds a live Bluetooth peer and adapter to
explicit numeric-comparison consent. The helper
acknowledges the bond before the receiver persists approval. Subsequent
wireless projection also requires the approved-peer handoff. Each AP activation
generates a fresh in-memory SSID and 63-character WPA2 passphrase conveyed over
the bonded Bluetooth link; that credential applies for the life of the active
AP until deactivation, rekey or revocation (`ForgetPhone` or error-703
revocation stops the AP, quarantines the interface and rotates
`/var/lib/aa-system-helper/ap.credentials`). Wireless projection listens on the
provisioned TCP port (default 5277) only while an approved activation is
admitting. Before activating the AP, the helper installs the `inet
aa_receiver_ap` nftables table (priority `-200`), which drops traffic to the
projection TCP port from non-AP interfaces, permits only client DHCP (UDP
68->67) and the projection TCP port on the AP interface, drops all other input
on that interface, and drops forwarding to and from it.

The receiver checks the session UID and registered consumer's D-Bus identity
for consumer-authorized operations (contract `1.30.0`), including
`SetNavigationFocus`, `GetNavigationFocus`,
`StartProjection`, `SetProjectionMode`, `SetTransportEnabled`,
`StopProjection`, `RequestAddPhone`, `ListPhones`, `ForgetPhone`,
`RequestIdrRecovery`, `SetDisplayViewport`, `SetScreenVisible`,
`SetLocationProvider`, `PushLocation`, the video, display, content-margin,
day/night and runtime-settings methods, and the managed resource-handoff
methods (`GetResources`, `GrantResource`, `RefuseResource`, `RevokeResource`,
`GetGrant`, `ReleaseAll`, `ResumeGrants`, `StartSession`, `ListAttachedPhones`,
`ConfirmScreenRetired`, `AdoptBondedPhone`, `LookupPhone`). Read-only status
methods (`GetState`, `GetCapabilities`, `GetExtendedCapabilities`, `Ping`,
`Introspect`) remain open before registration. The packaged
`aa-receiver.service` starts with `--pairing-only` as a startup default, not an
access control: a registered same-UID consumer can switch to `projection_ready`
at runtime through `SetProjectionMode`. Processes running as the trusted
session UID are inside the security boundary. The production helper uses the
fixed root-owned system bus socket and the client requires a root-owned helper.
Unix bus connections check the socket owner before authenticating and the
built-in bus adapter checks the GUID when pinned in the address. The session
bus still comes from the receiver's environment. If that environment is in
scope for a deployment, pin the trusted session bus address and GUID.

When supervising wired projection, the receiver spawns `aa-wired-receiver`
(`--no-bus`) under the same UID (no privilege crossing), bound with
`--managed-by`, `getppid()` and `PR_SET_PDEATHSIG` (`SIGKILL`), plus
`--managed-phone-id` (and `--managed-screen-gate` in managed screen mode). The supervisor
accepts consumer connections on `video.sock` (enforcing `SO_PEERCRED`) and
hands off the accepted socket over an `AF_UNIX` `SOCK_SEQPACKET` channel on fd
3 (`SCM_RIGHTS`), alongside the inherited input listener on fd 4; in managed
screen mode (contract `1.21.0`), `input.sock` connections must also present a
`kInputKindBind` (`3`) first record carrying the random 64-bit
`screen.open_token` drawn for the active screen-gate open. The worker's
`adopt_accepted` relies on the supervisor's peer check and does not
re-authorize the consumer UID, and the helper's executable-digest check covers
only the supervisor. Stream counters are shared between supervisor and worker
only (never sent to the consumer) through a `0600` `memfd` sealed with
`F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL` (not write-sealed, so both
same-UID sides update counters) and checked for size and magic on adoption.
Standalone and managed test installations are separated at startup via
`mode.conf`. The packaged `/usr/lib/android-auto-receiver/mode.py` is only the
provisioning source. Provisioning a test installation copies it to
`/etc/android-auto-receiver/mode.py`, and the persistent unit overrides launch
through that copy. It also installs `retire-helper` and `retire-receiver` there,
which `mode.py` runs as root during a switch. They only read the machine, and
their messages never quote a tool's output, which could name a phone or a
network. In standalone the launcher checks the mode and executes the
installed binary without a hash check. Only a managed test launch checks the
SHA-256 of all three pinned executables before exec and then verifies the
running image. Both are separate from the helper's own receiver digest check
(see [installation modes](docs/installation-modes.md)).

The helper's packaged D-Bus policy denies calls by default. The operator
provisions the session UID, receiver executable digest and a per-UID delivery
rule. For each request the helper resolves the unique caller and verifies the
UID, PID, process start time and executable digest. Privileged effects are
limited to the supported operations (plus read-only baseline queries
`GetBaselineV1` and `GetBluetoothBaselineV1` in helper `1.8.0`/`1.9.0`). Scoped grants expire, and the helper
rejects reused grants during its process lifetime. The helper uses wiped buffers for the copies of the AP passphrase
it controls and disables GDBus message debugging. GLib serialization, kernel
socket buffers, NetworkManager and an authorized debugger can still have access
to runtime secrets. See [system-helper authorization](docs/system-helper.md).

## Untrusted inputs and diagnostics

Treat phone bytes (USB, Bluetooth and Wi-Fi) and IPC frames as untrusted,
including after device approval. Framing, protocol parsing, IPC dispatch and
persistent-state parsing validate lengths, types and bounds before processing.
Video and input use local sockets with `SO_PEERCRED` peer checks. Audio leaves
through GStreamer `pulsesink` to the session's PulseAudio/PipeWire server
without a receiver-side peer check, placing the audio sink inside the
trusted-session boundary. Admission limits and deadlines mitigate resource
exhaustion. Compromised approved peers may still cause service degradation.

Structured diagnostics use field-level redaction and per-process pseudonyms
for identifiers. These labels use noncryptographic hashes for in-run
correlation. Do not publish raw logs, captures,
trust/helper state, AP credentials, Bluetooth link keys or the HU PEM.
Media telemetry has bounded queues and rate limits. The receiver does not
manage cumulative log retention. Configure and verify size and retention caps
in the deployment's journal or rotating log sink (#89 L13; see
[host log retention](docs/deploy.md#host-log-retention-journald)).

Optional GNSS location forwarding (`SetLocationProvider` / `PushLocation`,
contract `1.13.0`) shares consumer-supplied fixes with the connected approved
phone over the AAP sensor channel only after explicit registration and opt-in.
Fixes are validated for integer syntax, coordinate bounds and a 5-second
`CLOCK_BOOTTIME` freshness window, held only in a single in-memory slot (never
persisted to disk), withdrawn synchronously on consumer teardown, and excluded
from logs and qualification packages.

## Updates and removal

The Debian package ships a default-deny helper policy and service files.
Activation and credential provisioning are operator steps. Both packaged
systemd units set `LimitCORE=0`. Preserve that limit in custom units and
disable core dumps for manual receiver launches. Runtime and deployed
collector policy determine actual core retention.

After an upgrade or rollback, refresh the helper's configured digest from the
installed receiver and restart the affected services using the
[deployment procedure](docs/deploy.md). Package removal attempts to stop the
running helper before removing policy and reloads udev. Stop and disable the
user receiver before removal. Operator-owned credentials, phone approvals,
helper state, local policy overrides, retained deployment artifacts, logs and
OS Bluetooth pairings require separate cleanup. See the
[Debian package guide](docs/debian-package.md).

`ForgetPhone` revokes local projection approval. Wireless forget also requests
AP credential rotation and demotes the bond to refused. The BlueZ pairing
remains. If helper cleanup is incomplete, the call can return an error after
local revocation; the receiver automatically retries pending AP/bond
revocations in the background with bounded attempts and backoff, and the
consumer can also retry the same phone ID. Use the
Bluetooth UI to unpair if the bond itself should be removed. See
[ForgetPhone semantics](docs/INTEGRATION-CONTRACT.md#forgetphone-partial-outcomes-and-approved-phone-listing).

## Verification and limits

From a configured native `host-dev` build:

```sh
cmake --build --preset host-dev --target security_hardening_tests
ctest --preset host-dev --no-tests=error -R security_hardening --output-on-failure
python3 -B tools/tls/scan.py .
```

CTest also selects the same profile with `-L '^security_hardening$'`. The
fixtures cover authorized D-Bus (`ControlService`, `AccessControl`,
`CallBoundary`, `BusBoundary` and `BusSocketAuth`, including `StartProjection`,
`SetProjectionMode` and `SetTransportEnabled`), production `TlsRecordCodec`
(`transport_tls`) plus the compatibility handshake fixture, `VideoPeer` and
`InputPeer` local-socket peer checks, and wired admission flows. They assert
that unknown local peers and phones, malformed protobuf and insecure HU key
permissions fail closed. The profile also checks seeded framing fuzz smoke,
helper authorization, trust-store permissions, diagnostic redaction and
credential scanning, including the exact-path and digest rule.

The source-tree scanner recognizes key and certificate PEM armor, selected
GitHub token formats, historical HU filenames and pinned historical HU
digests, including supported re-encodings. It rejects symlinks, special files
and unreadable entries outside Git metadata and known top-level local
directories. In Git checkouts, it skips those directories only when ignored
and free of tracked paths. It also skips them in source archives. Coverage
excludes Git history, arbitrary binary containers and unrecognized secret formats.

The host profile uses disposable fixtures. Installed-system hardening and
storage retention remain deployment checks. Observed-sysroot ELF/runtime
qualification is tracked as an open item in
[the security audit](https://github.com/zucch1/android-auto-jetson/issues/89).

**CI trust (#89 M5).** Workflow files come from the pull request, so a pull
request can change the checks that judge it. GitHub does not block this. The
owner accepted it for v1.0 on 2026-12-22; the compensating practice is a closer
review of any pull request that changes `.github/` or the gate scripts.
