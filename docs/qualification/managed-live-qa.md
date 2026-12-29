# Managed-mode live checks

How to run the live A26 checks of [resource-handoff.md §7](../resource-handoff.md) (rows 2, 4-7 and 9), the first
approval of a USB phone (#455) and the managed restart (#496) on a Jetson. `tools/managed-qa/managed_qa.py` drives
them, judges them and puts the machine back. It stands in for `infotainmentd` and uses the uninstalled `aa-qa-*`
programs, so `mode.conf` is not changed.

> A run takes over the phone and the screen, and over Wi-Fi also the Jetson's Wi-Fi and Bluetooth. Ask the owner first.
> The host tests (`ctest -R managed_qa_runner_`) check the runner. They say nothing about a Jetson or a phone.

## Build

On the Jetson, before the phone is there:

```sh
cmake --preset host-release -DAA_MANAGED_QA=ON       # add -DAA_ENABLE_GPU_V4L2=ON for zero copy
cmake --build --preset host-release-low-mem --target managed-qa \
  aa-wireless-receiver aa-wired-receiver aa-dummy-display aa-system-helper
python3 -B tools/managed-qa/managed_qa.py list       # rows, checks, minutes; also with --transport radio
```

The last four targets are only for row 2. Zero copy has its own requirements, see [gpu-video.md](../gpu-video.md).

## Before a run

1. Stop the installed receiver: `systemctl --user stop aa-receiver.service`. Start it again afterwards; the runner
   leaves it alone. It stops and restarts the installed helper itself, which needs `sudo` without a password. Over USB
   you can instead stop `aa-system-helper.service` by hand.
2. Set `DISPLAY` and `XAUTHORITY` to the Jetson's desktop session, and find the phone's port
   (`grep -l . /sys/bus/usb/devices/*/idVendor`, for example `1-2.3`). Leave no other approved phone on USB.
3. Unlock the phone, start music, and show a moving picture such as map navigation. Without them row 5 is BLOCKED.
   The sound goes to a private null sink, made with PipeWire's `pw-cli`, so the Jetson stays silent.
4. For Wi-Fi, the phone must be paired with the Jetson, also be approved over USB (row 4 needs that), and the
   installation must have its `ap.conf`. The runner reads that file with `sudo`, so `sudo` must not ask for a password.
   Connect to the Jetson over the cable: the run takes Wi-Fi down, and refuses to start from an ssh session that uses it.
5. Without `--attended`, start it in `tmux` or with `nohup`, so a lost connection does not end it. An ended terminal
   stops the run and restores the machine.

## Run

```sh
# USB, nobody there: rows 2, 4, 5, 496 and 9. Row 4 then does not see the cable go in.
python3 -B tools/managed-qa/managed_qa.py run --build build/host-release --out ~/managed-usb-1 \
  --usb-port 1-2.3 --rows 2,4,5,496,9 --video-path gpu_zero_copy

# USB, with a person for the cable and the phone's screen
python3 -B tools/managed-qa/managed_qa.py run --build build/host-release --out ~/managed-usb-2 \
  --usb-port 1-2.3 --rows 4,455 --attended

# Wi-Fi: about an hour with the 1, 5 and 30 min rounds of row 6
AA_QA_PHONE_NAME='<Bluetooth name>' python3 -B tools/managed-qa/managed_qa.py run --transport radio \
  --build build/host-release --out ~/managed-radio-1 --usb-port 1-2.3 --attended --video-path gpu_zero_copy
```

If the phone's port can be switched off, `--unplug COMMAND --plug COMMAND` replaces the person at the cable. The
runner checks in `/sys` that the phone really left for 4 s.

Row 4 over Wi-Fi needs someone quick. One wireless attempt lasts 15 s, and the cable must go in during it. The runner
says when: phone unplugged, Bluetooth off, press Enter, then plug the cable in at **NOW**. It tries three times, and at
the end asks for Bluetooth back on and the cable out. Do that also when the row stops early: the later rows need it.

`--suspend 60` makes row 9 put the Jetson to sleep for a minute with `rtcwake`. The development Jetson hung both times
it slept with the desktop running (2026-12-27), so the runner blocks that check while `display-manager` runs. Have
someone next to the Jetson for it: if it does not wake up, they must press its power button.

| Row | Transport | Who is needed |
|---|---|---|
| 2 installation modes | USB | nobody; the switch itself and `proof_receiver` are always BLOCKED, see the limits |
| 4 no start by itself | both | USB: someone to pull the cable, or `--unplug`; Wi-Fi: also to switch the phone's Bluetooth |
| 5 hide, show, 10 crashes | both | nobody once music and a moving picture are on |
| 6 Wi-Fi revoked | Wi-Fi | nobody |
| 7 Bluetooth | Wi-Fi | nobody; a second device must be bonded with the Jetson |
| 535 Bluetooth taken back while the phone connects | Wi-Fi | nobody; blocked if the phone rarely tried to connect |
| 9 sleep | both | nobody; with `--suspend`, someone next to the Jetson |
| 455 first approval | USB | someone at the cable and looking at the phone |
| 496 managed restart | both | nobody |

For #455 the runner starts with an empty private phone list. The phone's real approval is neither read nor removed.
The receiver probes every USB device with a serial number, not only the phone, so unplug what you can.

Over Wi-Fi BlueZ asks an agent before it lets the phone open the Android Auto service. Infotainment's agent answers
that (resource-handoff.md §4.2); the runner instead marks the phone as trusted for the run. Without either, every attempt
expires in `phone_handoff`, and bluetoothd logs `Authentication attempt without agent`.

If `bluetoothctl` or `busctl` stops answering after a run, look at `sudo cat /proc/$(pidof bluetoothd)/stack`. On L4T
39.2 the kernel can deadlock when the Android Auto service goes away while the phone is connecting to it. Only a reboot
clears that.

Over Wi-Fi the bench helper starts without any bonds of its own. The runner therefore adopts the paired phone, as
infotainment will, into its private list and uses that in the later rows.

## Result

The runner prints every check and writes `result.json` in the `--out` directory.

- **PASS**: seen to be right.
- **FAIL**: seen to be wrong. This includes a receiver that ends by itself.
- **BLOCKED**: not seen. The text says what was missing. It is never a pass: fix the cause and rerun with `--rows`.

Exit status: 0 all passed, 1 something failed, 2 usage, 3 something blocked, 4 the machine was not put back.

Copy the printed checks into #269, #455 or #496 with the commit and the transport. `result.json` has no phone names
or Bluetooth addresses. **`raw/` and `restore.json` are private**: keep them off GitHub, and delete the directory when
the result is recorded.

The runner refuses to start, and changes nothing, while `~/MEASUREMENT_IN_PROGRESS` exists, a build is running, or
another receiver, display or bench program is running.

## Putting the machine back

It happens at the end of every run, also after Ctrl-C or a failure. If the runner itself was killed, or it printed
`NOT RESTORED`:

```sh
python3 -B tools/managed-qa/managed_qa.py restore --out ~/managed-radio-1
```

It first lets the helper end by itself, which takes the hotspot and its firewall table down, and then repeats the
commands saved in `restore.json`: installed helper, Wi-Fi connection, sound sink and private files. It
prints any that still fails, for you to run by hand. After a reboot, only the Wi-Fi and helper steps still matter.

## Limits

- Row 2's mode switch, power loss and rollback need a provisioned managed installation with
  infotainment's `retire-infotainment` installed in it, a reboot and the owner's go-ahead. Until then row 2 checks that the standalone session closed its
  [run record](../installation-modes.md#the-run-record), and runs
  `tools/mode/retire.py --check` with `sudo` after the standalone session, which only reads, and shows which claims of
  `retire-helper` and `retire-receiver` are clear ([what each one reads](../installation-modes.md#what-each-claim-rests-on)).
  A claim that is not clear is BLOCKED, because something else on the Jetson can also be the cause. A phone left in
  accessory mode after the session is one: unplug it and rerun with `--rows 2`. `retire-receiver` reads the records of the
  installed receiver, not the bench's: start and stop that one once before the first run.
- In #496 the runner reports a decoder failure. It does not break a real decoder.
- A managed wireless StartSession is one 15 s attempt. When the phone is too slow (`phone_handoff`), the runner asks
  again, up to three times, and notes it in the result. An attempt that ends in `ap_activation` or `bluetooth_link`
  counts against the check at once.
- On USB and Wi-Fi, row 5 requires a successful `input_forwarded` event for the visible tap and none
  for the hidden tap. This checks submission to the phone session. It cannot confirm how the phone responded.
- The bench screen process cannot ask for a keyframe by itself (resource-handoff.md §7). A picture that breaks in the
  middle of a session stays broken until the next open.
- Row 5 counts a crash as "GPU work in flight" when frames were arriving over zero copy just before it. It cannot see
  the GPU's own queue.
- These are functional checks. Frame rate, A/V sync and long runs have their own runbooks.
