# android-auto-jetson

An open-source Android Auto receiver for the NVIDIA Jetson. It lets a Jetson act as a car head unit: an Android phone connects over USB or Wi-Fi, and its Android Auto screen, sound and touch work through the Jetson.

It runs as a background service with no interface of its own. Your app draws the picture, sends touch and controls the session over D-Bus. A small test display is included so you can use it without writing an app first.

> **Pre-release.** Wired and wireless projection work on real phones, but there is no tagged release and qualification isn't finished. The project uses a reverse-engineered protocol. It isn't certified by or affiliated with Google, and it isn't approved for road use.

**Contents:** [Features](#features) · [Status](#status) · [How it works](#how-it-works) · [Try it without a phone](#try-it-without-a-phone) · [Run it with a phone](#run-it-with-a-phone) · [Use it from your app](#use-it-from-your-app) · [Direction](#direction) · [Documentation](#documentation) · [Contributing](#contributing)

Coding agents: start with [AGENTS.md](AGENTS.md).

## Features

- **Wired and wireless projection.** USB, or a Wi-Fi access point hosted by the Jetson with Bluetooth for the first contact.
- **Video:** H.264 by default, plus H.265, VP9 and AV1. Decoding runs in software or on the Jetson's hardware decoder, with an optional zero-copy GPU path.
- **Audio:** media, guidance and system sounds through PipeWire, kept in sync with the picture.
- **Input and sensors:** touch and keys, day/night mode, and optionally the car's GPS position.
- **Phone approval:** approve each phone once per transport before it can connect. A phone approved over USB still needs its own wireless approval. Unknown phones are refused.
- **Control API:** a versioned D-Bus interface for phones, sessions, display and settings.

Android Auto's voice assistant and phone calls have not been qualified.

## Status

_As of 2026-12-21. The [v1.0 tracker](https://github.com/zucch1/android-auto-jetson/issues/196) has the current state._

| Area | State |
|---|---|
| Wired, 1080p60 | A 10-minute test drive with the GPU zero-copy path [passed](https://github.com/zucch1/android-auto-jetson/issues/326) on 2026-12-11, as a diagnostic run. The longer runs remain. |
| Wireless, 720p30 | 30-minute and 2-hour runs from 2026-12-12 pass the wireless audio limits set later that day. A new 30-minute run then failed on audio underruns. Adaptive buffering fixed that in the next 30-minute run. A 2-hour run with it [remains](https://github.com/zucch1/android-auto-jetson/issues/186). |
| Wireless, 1080p60 | Works, at about 50 frames per second from the test phone. [Not qualified yet](https://github.com/zucch1/android-auto-jetson/issues/79). |
| Debian package and deployment | Built and used on the Jetson. The installed system [isn't fully qualified](https://github.com/zucch1/android-auto-jetson/issues/191). |
| Managed mode | Mostly built, with [host tests only](https://github.com/zucch1/android-auto-jetson/issues/269). Disabled in production. See [Direction](#direction). |

**Tested with:** Jetson Orin Nano on L4T R39.2.2 (Ubuntu 24.04), Samsung Galaxy A26 and Galaxy S24 Ultra. Other boards and phones may need changes; the packaged USB rule matches only the Samsung phones' USB ID (`04e8:6860`).

Public CI builds and tests on x86-64 and cross-builds a subset for ARM64. It never runs on a Jetson, so a green check says nothing about real hardware.

## How it works

```mermaid
flowchart LR
    phone[Android phone]
    subgraph jetson[Jetson]
        receiver["Receiver<br/>(user service)"]
        helper["aa-system-helper<br/>(root)"]
        app["Your app<br/>or aa-dummy-display"]
        pw[PipeWire]
    end
    phone <-->|USB or Wi-Fi| receiver
    receiver -->|video.sock| app
    app -->|input.sock| receiver
    app <-->|D-Bus control| receiver
    receiver --> pw
    receiver <-->|wireless setup| helper
```

| Program | What it does |
|---|---|
| `aa-wireless-receiver` | The installed service. Handles wireless sessions and starts the wired receiver when a wired phone is used. |
| `aa-wired-receiver` | Handles USB sessions. Can also run on its own. |
| `aa-system-helper` | Small root service for the Wi-Fi access point and Bluetooth setup. Everything else runs unprivileged. |
| `aa-dummy-display` | Test display: shows the picture and sends touch and keys. |
| `aa-wired-enrol` | Terminal tool to approve a USB phone. |

[ARCHITECTURE.md](ARCHITECTURE.md) covers the modules, threads and limits.

## Try it without a phone

This plays a 3-second synthetic test clip, a white dot moving on black, through the real control API, video socket, decoder and display. You need Ubuntu 24.04 on x86-64 or ARM64, and the packages listed in [HOST_BUILD.md](docs/HOST_BUILD.md#dependencies).

**1. Get the code and the one dependency the build won't download.** The build verifies its checksum.

```sh
git clone https://github.com/zucch1/android-auto-jetson.git
cd android-auto-jetson
mkdir -p .local/dependencies
curl -fL https://codeload.github.com/google/googletest/tar.gz/refs/tags/v1.15.2 \
  -o .local/dependencies/googletest-v1.15.2.tar.gz
```

**2. Build the test display and the replay receiver.** This took about a minute on a 16-thread laptop. On an 8 GB Jetson, add `--parallel 2`.

```sh
cmake --preset host-dev
cmake --build --preset host-dev --target aa-dummy-display aa-test-receiver
```

**3. Play the clip.** The private D-Bus session keeps it away from any receiver you already run. Close the window to stop.

```sh
dbus-run-session -- bash <<'EOS'
demo="$(mktemp -d)"
build/host-dev/aa-test-receiver \
  --video-socket "$demo/video.sock" --input-socket "$demo/input.sock" \
  --fixture tests/fixtures/media/h264_720p30_baseline_90f.h264 &
receiver=$!
trap 'kill "$receiver"; wait "$receiver"; rm -r -- "$demo"' EXIT
sleep 1
build/host-dev/aa-dummy-display --test-only-autostart \
  --video-socket "$demo/video.sock" --input-socket "$demo/input.sock"
EOS
```

Both programs print one JSON event per line. `video_decode_completed` means a frame was decoded and `video_presented` means it was drawn. The command exits with the display's status, so 0 means the display ran cleanly. Without a screen, run the same path as a test:

```sh
ctest --preset host-dev -R '^dummy_display_exec_replay$'
```

For consumer end-to-end tests with continuous audio, touch readback and managed screen handoff, use the [scripted phone](docs/scripted-phone.md).

## Run it with a phone

### What you need

- A Jetson with Ubuntu 24.04, a screen and a sound output.
- An Android phone with Android Auto. Read the USB ID note under [Status](#status) if it isn't one of the tested phones.
- **A head-unit credential.** Android Auto requires the head unit to present a certificate and private key. This repository doesn't include one, so you must supply your own as a PEM file with mode `0600`. See [TLS credentials](docs/tls-credentials.md#explicit-credentials).
- For wireless: a Wi-Fi adapter that can host a 5 GHz access point, and Bluetooth. The Jetson's RTL8822CE card needs a [rebuilt driver](docs/jetson-wifi-driver.md).

### Build the package

On an ARM64 Ubuntu 24.04 machine, such as the Jetson itself, follow [Building the Debian package](docs/debian-package.md). The result is `build/dist/android-auto-receiver_<version>_arm64.deb`. Install it on the Jetson:

```sh
sudo apt install ./build/dist/android-auto-receiver_<version>_arm64.deb
```

### Wired

This is the shortest route to a working session. It needs no root service, Wi-Fi or Bluetooth setup.

Find the phone's USB port with `lsusb -t`, or in `/sys/bus/usb/devices` (for example `1-2.1`). Then approve the phone once:

```sh
export HU_KEY_PATH="$HOME/.config/android-auto-receiver/hu.pem"
aa-wired-receiver --port 1-2.1 --wired-enrolment    # terminal 1
aa-wired-enrol                                      # terminal 2, within 2 minutes: answer y
```

Replug the phone and start a session:

```sh
aa-wired-receiver --port 1-2.1                      # terminal 1
aa-dummy-display                                    # terminal 2: F5 starts, F6 stops, F11 full screen
```

Only one receiver can run at a time, so stop `aa-receiver.service` first if you have enabled it. [Wired enrolment](docs/wired-enrolment.md) explains the approval steps and exit codes.

### Wireless and the installed service

The service needs setup that the package leaves to you on purpose:

1. Set your Wi-Fi interface, country and channel in `ap.conf`: [access point setup](docs/networkmanager-ap.md). Leave the channel out to use 36, which the installed service expects. For 40, 44 or 48, also do step 4.
2. Allow your user to talk to the root helper: [helper provisioning](docs/system-helper.md#explicit-fail-closed-provisioning-not-installed-by-this-task).
3. Give the service your credential: [service files and provisioning](docs/debian-package.md#service-files-and-provisioning).
4. Only if `ap.conf` sets a channel other than 36, give the receiver the same one. The helper refuses a mismatch. Run `systemctl --user edit aa-receiver.service` and add this, with your channel in place of 44:

   ```ini
   [Service]
   ExecStart=
   ExecStart=/usr/bin/aa-wireless-receiver --store-dir %S/android-auto-receiver --pairing-only --ap-channel 44
   ```

5. Start the root helper first, then the receiver as your own user. The receiver exits if it can't reach the helper.

   ```sh
   sudo systemctl enable --now aa-system-helper.service
   systemctl --user enable --now aa-receiver.service
   ```

6. Approve the phone from your app: [wireless enrolment sequence](docs/INTEGRATION-CONTRACT.md#wireless-enrolment-sequence-srcipccontrolpairingcpp-srcipccontrolcomparisoncpp). There is no terminal tool for wireless approval.

[`tools/deploy/aa-deploy.sh`](docs/deploy.md) installs, upgrades and rolls back the package over SSH. It was written for this project's own car computer and expects a separate project directory on the target; point `--infotainment-dir` at one or use `apt` as above.

## Use it from your app

Your app talks to the receiver in three ways:

| Channel | Used for |
|---|---|
| D-Bus, `org.custom.AndroidAutoReceiver` on the session bus | Approving phones, starting and stopping, display size, settings, state |
| `video.sock` | Encoded video frames to your app |
| `input.sock` | Touch and keys from your app |

Sound doesn't pass through your app; the receiver plays it through PipeWire.

With a receiver running, look at the API from a terminal:

```sh
busctl --user introspect org.custom.AndroidAutoReceiver /org/custom/AndroidAutoReceiver
busctl --user call org.custom.AndroidAutoReceiver /org/custom/AndroidAutoReceiver \
  org.custom.AndroidAutoReceiver1 GetExtendedCapabilities
```

A basic client:

1. Calls `RegisterConsumer`. One app can be registered at a time, and the session ends if it leaves the bus. Register from a process that survives a crash of your UI.
2. Calls `SetDisplayViewport`, then `SetProjectionMode("projection_ready")` if the receiver reports `pairing_only`, then `StartProjection`.
3. Reads frames from `video.sock`, decodes them with the C++ `DecodeHelper`, and sends touch to `input.sock`.

There is no SDK package yet. Build the C++ client libraries from a pinned checkout of this repository. [`tools/dummy-display`](tools/dummy-display/main.cpp) is a complete working client, and [INTEGRATION-CONTRACT.md](docs/INTEGRATION-CONTRACT.md) is the full specification.

## Direction

The goal for v1.0 is a receiver that a car's own infotainment app can rely on every day:

- **Wireless first,** at 1080p60 with hardware decoding and no pixel copies.
- **Managed mode.** Today the receiver takes the Wi-Fi, Bluetooth, sound and screen for itself ("standalone"). In managed mode the infotainment app owns that hardware, lends it to Android Auto and can take it back. Standalone stays available for tests and other users.
- **Separate sound streams,** so the infotainment app does the mixing and volume.
- **A tagged release** with recorded evidence from real phones.

The [v1.0 tracker](https://github.com/zucch1/android-auto-jetson/issues/196) lists what's left, and [resource handoff](https://github.com/zucch1/android-auto-jetson/issues/269) covers managed mode. The production interface itself is a separate project.

## Documentation

**Use and integrate**
- [Integration contract](docs/INTEGRATION-CONTRACT.md): D-Bus, sockets, audio and packaging. The [D-Bus notes](docs/dbus/README.md) and [XML](docs/dbus/org.custom.AndroidAutoReceiver1.xml) go with it.
- [Debian package](docs/debian-package.md) and [deployment](docs/deploy.md)
- [Wired enrolment](docs/wired-enrolment.md), [access point setup](docs/networkmanager-ap.md), [system helper](docs/system-helper.md) and [TLS credentials](docs/tls-credentials.md)
- [Installation modes](docs/installation-modes.md): standalone and managed

**Understand the internals**
- [Architecture](ARCHITECTURE.md)
- [Video pipeline](docs/video-pipeline.md), [GPU video](docs/gpu-video.md) and [audio sink policy](docs/audio-quantum.md)
- [Wireless handoff](docs/wireless-handoff.md), [Bluetooth](docs/task36-bluez.md) and [enrolment ordering](docs/enrolment-ordering.md)
- [Resource handoff design](docs/resource-handoff.md): the reasoning behind managed mode. Its interface sketches are outdated; the integration contract is current.

**Build and test**
- [Host build](docs/HOST_BUILD.md), [dependencies](docs/DEPENDENCIES.md) and [Jetson sysroot](docs/SYSROOT.md)
- [Reproducing CI locally](docs/ci-local.md) and [AASDK ABI checks](docs/aasdk-abi.md)
- [Live test runbooks](docs/qualification/) and the [capability report](docs/capability-gate.md), a snapshot from October 2026

## Contributing

Work happens on short-lived `aa/<topic>` branches, one topic per pull request, squash-merged into `main` once CI passes. [CONTRIBUTING.md](docs/CONTRIBUTING.md) has the workflow and CI details. For a normal edit-and-test loop:

```sh
cmake --build --preset host-dev
ctest --preset host-quick     # skips the slow tests
ctest --preset host-dev       # full suite, before opening a pull request
```

The audio tests need a running PipeWire session. See [HOST_BUILD.md](docs/HOST_BUILD.md) for that and other host requirements.

Never commit private keys, phone identifiers or phone captures. Report security problems privately, as described in [SECURITY.md](SECURITY.md).

## License

Project-owned code is **GPL-3.0-or-later**; see [LICENSE](LICENSE). Third-party parts keep their own terms, listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). AASDK carries per-file GPL-3.0-or-later grants. The Open Android Auto reference files have an unresolved version scope: their file headers say GPL-3.0-or-later, while the upstream project as a whole reads as GPL version 3. The combined receiver is therefore distributed under **GPL version 3**, which every reading permits.
