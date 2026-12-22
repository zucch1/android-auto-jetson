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

The host fixture uses an in-memory wired transport and test handshake with one preapproved synthetic peer. It exercises the production control service, session and media paths without device discovery, pairing or hardware. Managed mode exercises screen handoff only. It produces no audio pending separate managed streams in [#235](https://github.com/zucch1/android-auto-jetson/issues/235).

## Differences from the packaged supervisor

The fixture omits the optional capabilities `video.settings`, `display.description`, `display.day_night`, `settings.apply_now` and `settings.runtime`. Check `GetExtendedCapabilities` before using those features. The wired fixture reports `transport.wireless.enabled=false`. Managed `wifi` and `bluetooth` grants can succeed immediately because there are no hardware hooks. A successful grant here proves nothing about device access or release.
