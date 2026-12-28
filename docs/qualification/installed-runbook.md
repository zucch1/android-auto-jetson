# Installed Jetson qualification runbook (#191)

A procedure, not evidence. It qualifies the installed package for `installed-jetson-e2e` and
`live-jetson-rollback` in [docs/READINESS.md](../READINESS.md).

- Every step writes its own file into `$session`. If a step fails, repeat that step only.
- **Lost? Run `python3 -B tools/qualification/installed_probe.py`.** It changes nothing. It prints what
  is installed, what a rollback would restore, and a `FIX` line with the exact command for each fault.
- `python3 -B tools/qualification/check_installed.py session "$session"` lists what passed and what is left.
- **[OWNER]** marks what needs the owner: about 15 minutes in all (5 in section 2, 2 in section 6, 8 in section 7).

Run everything on the Jetson as the session user, from a clean checkout of the candidate commit, in a
terminal where `sudo -n true` works. The candidate must be the newest commit on `main`: once a later source
change lands, its evidence no longer covers `main`. Paste this into every new terminal:

```sh
cd ~/aa-candidate                          # the candidate checkout; use a short path
session=~/aa-session; mkdir -p -m 700 "$session"
stage="$PWD/build/stage"; build="$PWD/build/host-release"; target="$USER@127.0.0.1"
phone=ADB_SERIAL; approved=NUMBER; alias="PHONE BLUETOOTH NAME"; ap=AP_INTERFACE; port=1-2.1
state=~/.local/state/android-auto-receiver # approved phones and the credential
export HU_KEY_PATH=CREDENTIAL_PATH
export AA_DISPLAY=:0 AA_XAUTHORITY="/run/user/$(id -u)/gdm/Xauthority"; screen="$AA_DISPLAY,$AA_XAUTHORITY"
media=(--media-uri file:///sdcard/Music/TONE.opus --media-type audio/ogg
       --media-component org.videolan.vlc/org.videolan.vlc.StartActivity)
wireless=(--transport wireless --phone-id "$approved" --ap-interface "$ap")
```

## 1. Build packages A and B (no owner)

B is the candidate. A is a commit a little earlier on `main`, and not older than the installed package, or
APT refuses it. Build B, and **keep `build/host-release` and the stage**:

```sh
export SOURCE_DATE_EPOCH="$(git show -s --format=%ct HEAD)"
cmake --preset host-release -DAA_ENABLE_DEB_PACKAGE=ON -DAA_ENABLE_GPU_V4L2=ON
cmake --build --preset host-release-low-mem --target receiver-deb-binaries
rm -rf -- "$stage"
DESTDIR="$stage" cmake --install build/host-release --prefix /usr --component receiver-deb --strip
tools/packaging/build-deb.py "$stage" build/dist
cp build/host-release/CMakeCache.txt "$stage/"            # section 6 passes the stage as --build-dir
```

The owner chose GPU video for this Jetson's package on 2026-12-28, so add `--video-setup gpu-1080p60` to every
smoke and soak below. If configure stops, stage GoogleTest ([README step 1](../../README.md#try-it-without-a-phone))
and install the [host requirements](../HOST_BUILD.md). Where the development packages live in a private prefix
instead, also set `PATH`, `PKG_CONFIG_PATH`, `LD_LIBRARY_PATH` and `-DCMAKE_PREFIX_PATH` to it, and run
`build-deb.py` without that `LD_LIBRARY_PATH`. If `GL/glcorearb.h` is only there too, add its include folder to `CPATH`.

Build A the same way in a second checkout. Then set `A=` and `B=` to the two `.deb` paths, here and in the
block above.

## 2. [OWNER] Prepare the Jetson (5 minutes, once)

1. Log limits: run the block in [docs/deploy.md](../deploy.md#host-log-retention-journald). It raises the
   limit for the whole Jetson from 200M to 256M.
2. The credential's path, for the service and for the tools that start the receiver over SSH:
   ```sh
   mkdir -p ~/.config/systemd/user/aa-receiver.service.d
   printf '[Service]\nEnvironment=HU_KEY_PATH=%s\n' "$HU_KEY_PATH" \
     > ~/.config/systemd/user/aa-receiver.service.d/10-hu-key.conf
   systemctl --user daemon-reload
   # First line of ~/.bashrc, because SSH commands stop reading further down. Safe to repeat.
   touch ~/.bashrc && { printf 'export HU_KEY_PATH=%q\n' "$HU_KEY_PATH"; sed '/^export HU_KEY_PATH=/d' ~/.bashrc; } \
     > "$session/bashrc" && cat "$session/bashrc" > ~/.bashrc
   ```
3. Let the tools reach this Jetson over SSH. Accept the host key once; then this must print `ready`
   without a question. If it asks for a password, run `ssh-copy-id "$target"` first.
   ```sh
   ssh "$target" 'test -r "$HU_KEY_PATH" && sudo -n true && echo ready'
   ```

## 3. Prove the build, before anything is installed (no owner)

```sh
python3 -B tools/qualification/installed_probe.py --out "$session/before.json"
python3 -B tools/qualification/check_installed.py prove "$A" "$B" --build-dir "$build" --session "$session"
```

This proves that the kept build tree, installed and stripped, gives exactly the files in B. It also checks the
versions, the credential, the log limits and the helper pin. If it names one of those, repeat that part of section 2. It
writes `packages.json`, and `provenance.json` for the soaks.

## 4. Soaks from the build tree (no owner, about 6 hours)

Nothing here needs the new package. Stop the service if it runs, tell the other agents to build nothing, and run
the wired soak:

```sh
systemctl --user stop aa-receiver.service; touch ~/MEASUREMENT_IN_PROGRESS
tools/wired-qa/aa_drive_smoke.py run --serial "$phone" --port "$port" --build-dir "$build" \
  --display-env "$screen" "${media[@]}" --out "$session/soak-smoke-wired"
tools/perf/aa_soak_chain.py --host "$target" --phone-serial "$phone" --port "$port" --build-dir "$build" \
  --receiver "$build/aa-wired-receiver" --display "$build/aa-dummy-display" --store "$state/approved-phones.json" \
  --drive-smoke "$session/soak-smoke-wired/result.json" --provenance "$session/provenance.json" \
  --display-env "$screen" "${media[@]}" --out "$session/soak-wired"
```

For wireless, the helper trusts one receiver only, named in `/etc/android-auto-receiver/receiver.sha256`. Name
the build tree's receiver first:

```sh
sha256sum "$build/aa-wireless-receiver" | cut -d' ' -f1 \
  | sudo tee /etc/android-auto-receiver/receiver.sha256 >/dev/null && sudo systemctl restart aa-system-helper.service
```

Run the same two commands with `"${wireless[@]}"` added, `aa-wireless-receiver` as the receiver, and `wireless`
in the folder names. The phone stays on its cable. Once the receiver runs, connect HFP:
`tools/wireless-qa/aa-hfp-link-test-only.sh connect "$alias"`.

While it runs, the Jetson's Wi-Fi is the access point, so reach the Jetson by cable.

**Then always name the installed receiver again**, also after a failure:

```sh
rm -f ~/MEASUREMENT_IN_PROGRESS
sha256sum /usr/bin/aa-wireless-receiver | cut -d' ' -f1 \
  | sudo tee /etc/android-auto-receiver/receiver.sha256 >/dev/null && sudo systemctl restart aa-system-helper.service
```

Export the results to `docs/qualification/wired.json` and `wireless.json`
([tools/qualification/README.md](../../tools/qualification/README.md)), with `provenance.json` as their provenance.

## 5. Install A, then upgrade to B (no owner)

Ask infotainment's agent to stop, and to leave `~/Desktop/infotainment` alone until section 8 is done. Then probe
`before` again, because that checkout may have changed. **Install nothing until `before` and both soaks say PASS:**

```sh
python3 -B tools/qualification/installed_probe.py --out "$session/before.json"
python3 -B tools/qualification/check_installed.py session "$session"
```

```sh
tools/deploy/aa-deploy.sh "$target" "$A" --confirm-jurisdiction US
systemctl --user daemon-reload && systemctl --user restart aa-receiver.service
python3 -B tools/qualification/installed_probe.py --out "$session/installed.json"
tools/deploy/aa-deploy.sh "$target" "$B" --confirm-jurisdiction US
systemctl --user daemon-reload && systemctl --user restart aa-receiver.service
python3 -B tools/qualification/installed_probe.py --out "$session/upgraded.json"
python3 -B tools/qualification/check_installed.py session "$session"   # installed and upgraded: PASS
```

## 6. Installed programs with the phone (about 40 minutes)

**[OWNER] 2 minutes:** plug in the phone and unlock it. Then, with the service stopped:

```sh
systemctl --user stop aa-receiver.service; touch ~/MEASUREMENT_IN_PROGRESS
installed=(--serial "$phone" --build-dir "$stage" --display /usr/bin/aa-dummy-display --display-env "$screen")
tools/wired-qa/aa_drive_smoke.py run "${installed[@]}" "${media[@]}" --port "$port" \
  --receiver /usr/bin/aa-wired-receiver --out "$session/wired"
tools/wired-qa/aa_drive_smoke.py run "${installed[@]}" "${media[@]}" "${wireless[@]}" \
  --receiver /usr/bin/aa-wireless-receiver --out "$session/wireless"       # connect HFP once it runs
tools/wired-qa/run-wired-recovery-qa.sh --host "$target" --port "$port" --adb-serial "$phone" \
  --receiver /usr/bin/aa-wired-receiver --display /usr/bin/aa-dummy-display \
  --store "$state/approved-phones.json" --out "$session/recovery.json"
rm -f ~/MEASUREMENT_IN_PROGRESS                                               # the deploy tool refuses while it exists
```

To repeat a smoke, delete its folder first (`rm -r "$session/wired"`). The recovery run locks the phone.

## 7. [OWNER] Rollback to A within 60 seconds (8 minutes)

The restarted service waits for a display to ask for projection: **F7, then F5** in the display window. **Rehearse
once**: the restart alone has taken 22 s.

1. Unlock the phone. Start the service and the display, and connect HFP:
   ```sh
   systemctl --user restart aa-receiver.service
   DISPLAY=$AA_DISPLAY XAUTHORITY=$AA_XAUTHORITY /usr/bin/aa-dummy-display > "$session/display.log" 2>&1 &
   tools/wireless-qa/aa-hfp-link-test-only.sh connect "$alias"
   ```
   Click the display window, press F7, then F5, and wait for the phone's picture.
2. Start the rollback. The time runs from this command until new pictures are drawn:
   ```sh
   tools/deploy/aa-deploy.sh "$target" --rollback \
     && systemctl --user daemon-reload && systemctl --user restart aa-receiver.service && echo PRESS F7 THEN F5
   ```
3. At `PRESS F7 THEN F5`, click the display window and press **F7**, then **F5**. Swipe the map on the phone's picture.
   If no picture comes in the rehearsal, run the HFP line of step 1 again after the restart, and do the same when timed.
4. With the picture moving:
   ```sh
   python3 -B tools/qualification/installed_probe.py --display-log "$session/display.log" --out "$session/rolled-back.json"
   python3 -B tools/qualification/check_installed.py session "$session"
   ```

After the rehearsal, or a time of 60 s or more, install B again (first command of section 8) and repeat from
step 1. A rollback works once per upgrade. Close the display when `rolled-back` passes.

## 8. Leave B installed (no owner)

```sh
tools/deploy/aa-deploy.sh "$target" "$B" --confirm-jurisdiction US
systemctl --user daemon-reload
python3 - "$session/before.json" <<'PY'
import json, subprocess, sys
was = json.load(open(sys.argv[1]))['services']['aa-receiver.service']['ActiveState']
subprocess.run(['systemctl', '--user', 'restart' if was == 'active' else 'stop', 'aa-receiver.service'], check=True)
print('aa-receiver.service was', was, 'before the session, and is so again')
PY
python3 -B tools/qualification/installed_probe.py --out "$session/final.json"
python3 -B tools/qualification/check_installed.py session "$session" --write
```

The last command writes `docs/qualification/installed.json` only when every step passes. Tell infotainment's
agent that the Jetson is free. Link the receipt in both rows of `docs/READINESS.md`, commit it with the soak
exports and nothing else, and check:

```sh
python3 -B tools/qualification/check_privacy.py docs/qualification
python3 -B tools/readiness/check.py docs/READINESS.md
```

Keep `$session` private: the smoke folders hold the phone's serial number. Delete it, the build trees and the
second checkout when the evidence is merged.

## When something fails

Run the probe first; its `FIX` lines are the repair. These need more than that:

| What you see | What it means and what to do |
| --- | --- |
| The deploy tool failed before "package and configuration changes completed" | The probe shows which version is installed. Run the same deploy command again. |
| It failed after that line, about the infotainment tree | The package **is** installed. Find out who changed the tree, then restart at section 5. If B is already installed, run `aa-deploy.sh "$target" --rollback` before that, because APT refuses A over B. |
| `apt` refuses A as a downgrade | A is older than the installed package. Build A from a later commit. Nothing changed. |
| B is broken and the Jetson is needed now | `tools/deploy/aa-deploy.sh "$target" --rollback`, then `systemctl --user daemon-reload && systemctl --user restart aa-receiver.service` |
| The rollback says there is nothing to restore | It was used already, so A is installed. Install B, then roll back again. |
| The session must stop early | Do section 8 without `--write`. B is then installed, and the services and the helper pin are right. |

## What this does not show

The wired projection record and the wireless recovery receipts carry no program hash. Wireless recovery of the
installed programs rests on the equal build that was soaked and on the service restarts here. The files in
`$session` are trusted as the tools wrote them; editing them by hand is not detected.
