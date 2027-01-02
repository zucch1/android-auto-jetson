# A scripted phone for consumer tests

Build the host target after [staging GoogleTest](../README.md#try-it-without-a-phone).

```sh
cmake --preset host-dev
cmake --build --preset host-dev --target aa-scripted-phone
```

The [external test](../tests/wired_e2e/scripted_phone.py) is a small controller and UI client. It needs Python 3 with dbus-python, dbus-run-session, PipeWire with pipewire-pulse, WirePlumber, pactl and parec. On Linux with unprivileged user namespaces and iproute2, run both modes with only loopback.

```sh
unshare -Urn sh -ec '
  ip link set lo up
  ctest --preset host-dev -R "^scripted_phone$" --output-on-failure
'
```

Without namespace support, run just the ctest command. The test starts a private session bus and a private PipeWire null sink. Missing runtime tools or dbus-python skip the test locally and fail it when `CI` is set.

## Launch from infotainment

Run the controller, UI and this child on the same private session bus. Give the child short socket paths in a directory owned by the test user with mode 0700. For standalone, provide a private Pulse server or PipeWire's Pulse endpoint through the environment. The receiver uses the normal pulsesink route and **will play on your default output** if you omit isolation.

This example starts the child in a private environment. Replace the comment with the consumer test command so it inherits the same environment. The wrapper sets a temporary home, config and runtime directory, creates the sink named `scripted` and removes the environment on exit.

```sh
dbus-run-session -- tests/wired_e2e/private_audio.sh bash -e <<'SH'
build/host-dev/aa-scripted-phone \
  tests/fixtures/media/h264_720p30_baseline_90f.h264 \
  "$XDG_RUNTIME_DIR/video.sock" "$XDG_RUNTIME_DIR/input.sock" \
  >"$XDG_RUNTIME_DIR/phone.jsonl" &
receiver=$!
trap 'kill "$receiver"; wait "$receiver"' EXIT
# Run the consumer here. Record scripted.monitor with parec.
SH
```

Read newline-delimited JSON on stdout continuously. Wait for `{"event":"ready"}` before registering. Keep that D-Bus connection alive independently of the UI. Stop the child with SIGTERM and wait for exit.

* **Standalone.** Own a well-known bus name and pass it to `RegisterConsumer`. Call `SetProjectionMode("projection_ready")`, then `StartProjection`. As in the packaged supervisor, negotiation waits until a video client connects or the controller calls `SetScreenVisible`. Until then, `GetState` can report `projecting` while the output stays silent. After negotiation the phone sends a continuous 500 Hz media tone (48 kHz stereo) through the receiver's mixed output. Use `SetScreenVisible(false)` to hide the picture before startup or while projecting. Sound continues through a hide or a UI crash while the controller stays registered. A replacement UI can reconnect directly. On show, discard any stale socket data and resume on the new IDR.
* **Picture and touch.** The supplied 720p30 H.264 fixture loops. Set margins before starting. Use the effective geometry from `GetContentMarginsStatus` to crop and map coordinates. As with the packaged wired worker, a change during projection needs a session restart. Recorded pixels cannot reflow. Send touch over input.sock as in the [integration contract](INTEGRATION-CONTRACT.md). A line such as `{"event":"touch","action":"down","x":815,"y":312}` reports the decoded phone-side AAP InputReport in stream pixels. Actions are `down`, `move` and `up`.
* **Managed.** Append the controller's well-known bus name as the fourth argument. Register, read the incarnation and barrier from `GetResources`, then call `ResumeGrants`. Use the approved wired entry from `ListAttachedPhones` with `StartSession`. Grant `screen` and attach video. Once the gate opens, bind the first input record to `screen.open_token`. Reconnect input with the new token after every reopen. Never log tokens.
* **Managed UI loss.** Close the UI sockets while keeping the controller registered. The replacement picture waits for `ConfirmScreenRetired` with the old grant and attachment. Confirm only once decoder and GPU work have ended. To end the session and release grants, call `ReleaseAll`, confirm any outstanding retirement and check `barrier.outcome`.

The host fixture uses an in-memory wired transport and test handshake with one preapproved synthetic peer. It exercises the production control service, session and media paths without device discovery, pairing or hardware. Managed mode exercises the screen handoff and the draft audio handoff. It never opens a sound output.

## Managed sound

Managed mode is the end-to-end seam for `audiod` and `infotainmentd` (#235). [audio-handoff.md](audio-handoff.md) has the
whole protocol, and only this program and `aa-qa-receiver` offer it: `audio.handoff.draft=2`, `audio.handoff.video=idle`. So `audio`
grants need the two terms of its §2.2. [scripted_audio.py](../tests/wired_e2e/scripted_audio.py) is a complete small
controller and `audiod` in Python, and [aa-audio-consumer](../tools/audio-consumer/README.md) is a silent `audiod`.

The phone speaks as soon as its session starts, with one credit per role, as on USB. What it does without a credit and
after a focus change is what an A26 did on USB (audio-handoff.md §§5, 8):

| Role | Sound | When |
|---|---|---|
| Media | 500 Hz, 48 kHz stereo, 2048 frames per delivery | Always, except after states 3, 5 and 7. After 5 a gain (1, 2, 4 or 6) starts it again as a new stream. After 3 only `play` does |
| Guidance | 1000 Hz, 16 kHz mono, 1024 frames | A prompt of 1.92 s every 5 s |
| System | 2000 Hz, 16 kHz mono, 1024 frames | A sound of 256 ms every 3 s |

A revoke sends the phone state 5. So after a new grant the music waits for your `SetAudioFocus` with 1. An A26 returns
about 1.5 s after the gain, this phone at once.

Like the A26 it buffers 341 ms while it can't send, and what doesn't fit is lost in the phone: the stamps jump and the
receiver reports it as `suspected`. **It doesn't wait longer than 400 ms for a credit:** then it sends the next delivery
anyway, past its window. A receiver that withholds credits loses its session that way.

Also like the A26, **it repeats `focus gain` every 0.5 s until it gets any answer**, ten times. Then it gives up, and its
music stays off until `play`. The repeats are one request: one signal, one id.

Write one command per line on stdin. Each is answered on stdout by `{"event":"ok"}`, or `{"event":"error","reason":…}`
with `bad_command` or `no_session`.

| Command | Effect |
|---|---|
| `focus gain`, `transient`, `duck` or `release` | The phone asks for the focus. Each answer or change it gets appears as `{"event":"audio_focus","state":1,"unsolicited":false}` |
| `play` | Someone presses play. Needed after state 3. Without the focus the phone asks for it (gain) |
| `stall MS` | The phone sends no sound for that long, then what its buffer kept |
| `jump MS` | Its clock steps, back with a negative number. Sound goes on |
| `prompt guidance` or `prompt system` | One starts now, unless it is already speaking |
| `reconnect` | The link drops and the same phone comes back: a new audio session under the same grants |
| `counts` | `{"event":"counts","media":{"sent":…,"lost":…,"outstanding":…},…}`: frames the phone sent and lost, and deliveries that were not acknowledged yet |

Per role, `sent` equals `submitted` plus `overflow` of all grants plus `audio.ungranted.<role>`, read while the phone is stalled.
Use `StopProjection` or `StartSession` with phone 0 to end a session from the controller's side. The same checks run with

```sh
cmake --build --preset host-dev --target aa-scripted-phone aa-test-grantor aa-audio-consumer
ctest --preset host-dev -R '^scripted_audio'
```

By hand, `aa-test-grantor --consumer-name NAME` does the controller's part: `grant audio 0 0 capacity_ms=4000
idle_hold_ms=60`, `start wired 7`, `resources` for the session, then `audio-open GRANT SESSION build/host-dev/aa-audio-consumer`,
`audio-focus GRANT SESSION 1`, `revoke audio GRANT 5000 other_app` and `audio-confirm GRANT SESSION drained`.

## Differences from the packaged supervisor

The fixture omits the optional capabilities `video.settings`, `display.description`, `display.day_night`, `settings.apply_now` and `settings.runtime`. Check `GetExtendedCapabilities` before using those features. The wired fixture reports `transport.wireless.enabled=false`. Managed `wifi` and `bluetooth` grants can succeed immediately because there are no hardware hooks. A successful grant here proves nothing about device access or release.
