#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""#160/#179: the test-only HFP operator tool verifies HFP via bluetoothd journal cursors.

busctl, sudo, journalctl and pw-dump are stubbed on PATH; no Bluetooth, PipeWire or root is touched.
"""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools/wireless-qa/aa-hfp-link-test-only.sh"
DEVICE = "/org/bluez/hci0/dev_02_00_00_00_00_01"
ADDRESS = "02:00:00:00:00:01"
OTHER_ADDRESS = "02:00:00:00:00:99"
INVOCATION = "0123456789abcdef0123456789abcdef"
NEXT_INVOCATION = "fedcba98765432100123456789abcdef"
HFP_AG = "0000111f-0000-1000-8000-00805f9b34fb"

BUSCTL = r'''#!/usr/bin/env bash
state=$AA_STUB_DIR
case "$1 $2" in
  "--list tree") printf '/\n/org/bluez/hci0\n%s\n' "$AA_STUB_DEVICE"; exit 0 ;;
esac
if [ "$1" = get-property ]; then
  case "$5" in
    Alias) echo 's "Test Phone"' ;;
    Paired) echo 'b true' ;;
    Connected) cat "$state/connected" 2>/dev/null || echo 'b false' ;;
  esac
  exit 0
fi
if [ "$1" = call ]; then
  echo "$5 $7" >> "$state/calls"
  case "$5" in
    ConnectProfile) mode=$(cat "$state/connect"); ;;
    DisconnectProfile) mode=$(cat "$state/disconnect"); ;;
    *) exit 9 ;;
  esac
  case "$mode" in
    hfp)
      echo 'b true' > "$state/connected"
      touch "$state/hfp"
      printf 'src/service.c:change_state() 0xaaaa1111: device %s profile Hands-Free unit state changed: disconnected -> connecting (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      printf 'src/service.c:change_state() 0xaaaa1111: device %s profile Hands-Free unit state changed: connecting -> connected (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      ;;
    hfp-then-drop)
      echo 'b true' > "$state/connected"
      printf 'src/service.c:change_state() 0xaaaa1111: device %s profile Hands-Free unit state changed: connecting -> connected (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      printf 'src/service.c:change_state() 0xaaaa1111: device %s profile Hands-Free unit state changed: connected -> disconnecting (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      printf 'src/service.c:change_state() 0xaaaa1111: device %s profile Hands-Free unit state changed: disconnecting -> disconnected (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      ;;
    le)
      echo 'b true' > "$state/connected"
      printf 'src/service.c:change_state() 0xaaaa2222: device %s profile gap-profile state changed: connecting -> connected (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      ;;
    hfp-bearer-down)
      echo 'b false' > "$state/connected"
      printf 'src/service.c:change_state() 0xaaaa1111: device %s profile Hands-Free unit state changed: connecting -> connected (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      ;;
    gateway-only)
      echo 'b true' > "$state/connected"
      printf 'src/service.c:change_state() 0xaaaa3333: device %s profile Hands-Free Voice gateway state changed: connecting -> connected (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      ;;
    no-debug)
      echo 'b true' > "$state/connected"
      printf 'bluetoothd[999]: Endpoint registered\n' >> "$state/journal"
      ;;
    down)
      echo 'b false' > "$state/connected"
      rm -f "$state/hfp"
      printf 'src/service.c:change_state() 0xaaaa1111: device %s profile Hands-Free unit state changed: connected -> disconnecting (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      printf 'src/service.c:change_state() 0xaaaa1111: device %s profile Hands-Free unit state changed: disconnecting -> disconnected (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      ;;
    down-keep-link)
      echo 'b true' > "$state/connected"
      rm -f "$state/hfp"
      printf 'src/service.c:change_state() 0xaaaa1111: device %s profile Hands-Free unit state changed: connected -> disconnecting (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      printf 'src/service.c:change_state() 0xaaaa1111: device %s profile Hands-Free unit state changed: disconnecting -> disconnected (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      ;;
    down-bearer-only)
      echo 'b false' > "$state/connected"
      rm -f "$state/hfp"
      ;;
    vacuum-connected|vacuum-disconnected)
      echo 'b true' > "$state/connected"
      touch "$state/journal-vacuumed"
      case "$mode" in
        vacuum-connected) transition='connecting -> connected' ;;
        vacuum-disconnected) transition='disconnecting -> disconnected' ;;
      esac
      printf 'change_state() device %s profile Hands-Free unit state changed: %s (0)\n' \
        "$AA_STUB_ADDRESS" "$transition" >> "$state/journal"
      ;;
    restart-keep-link)
      echo 'b true' > "$state/connected"
      touch "$state/restarted"
      ;;
    stuck-keep-link)
      echo 'b true' > "$state/connected"
      ;;
    stuck-connected)
      echo 'b true' > "$state/connected"
      printf 'src/service.c:change_state() 0xaaaa1111: device %s profile Hands-Free unit state changed: connecting -> connected (0)\n' "$AA_STUB_ADDRESS" >> "$state/journal"
      ;;
    notconnected) echo "Call failed: org.bluez.Error.NotConnected" >&2; exit 1 ;;
    *) echo "Call failed: org.bluez.Error.Failed" >&2; exit 1 ;;
  esac
  exit 0
fi
exit 9
'''
SUDO = '#!/usr/bin/env bash\n[ "$1" = -n ] && shift\n[ "$1" = timeout ] && shift 2\nexec "$@"\n'
SYSTEMCTL = r'''#!/usr/bin/env bash
[[ "$*" == "show --property=InvocationID --value bluetooth.service" ]] || exit 9
if [[ -f "$AA_STUB_DIR/restarted" ]]; then
  printf '%s\n' "$AA_STUB_NEXT_INVOCATION"
else
  printf '%s\n' "$AA_STUB_INVOCATION"
fi
'''
# Journal positions have real systemd cursor fields. Same-second entries
# differ in sequence and microseconds. A missing cursor can seek elsewhere.
JOURNALCTL = r'''#!/usr/bin/env python3
import json
import os
import sys
from pathlib import Path

state = Path(os.environ["AA_STUB_DIR"])
args = sys.argv[1:]
with (state / "journalctl-args").open("a") as out:
    print(" ".join(args), file=out)
if (state / "journal-unreadable").exists():
    sys.exit(1)

def history(name):
    path = state / name
    return path.read_text().splitlines() if path.exists() else []

current = os.environ["AA_STUB_INVOCATION"]
previous = "fedcba9876543210fedcba9876543210"
messages = [(previous, msg) for msg in history("prior-journal")]
messages.append((current, "bluetoothd[999]: Started"))
messages.extend((current, msg) for msg in history("journal"))
entries = [
    {
        "__CURSOR": f"s=3414c9c985e341c8ac5844f745c1c895;i={i:x};"
                    f"b=44c8543be52b450b8c01cba41e6a93e8;m={i:x};"
                    f"t={1700000000000000 + i:x};x=2a987ee2af105172",
        "_SYSTEMD_INVOCATION_ID": invocation,
        "MESSAGE": message,
    }
    for i, (invocation, message) in enumerate(messages, 1)
]
if "--show-cursor" in args:
    if not (state / "journal-no-cursor").exists():
        print("-- cursor:", entries[-1]["__CURSOR"])
        (state / "cursor-count").write_text(str(len(entries)))
    sys.exit(0)

if (state / "journal-vacuumed").exists():
    # Drop the oldest entries through the captured cursor.
    entries = entries[int((state / "cursor-count").read_text()):]
for option in ("--cursor", "--after-cursor"):
    if option in args:
        cursor = args[args.index(option) + 1]
        for i, entry in enumerate(entries):
            if entry["__CURSOR"] == cursor:
                entries = entries[i + (option == "--after-cursor"):]
                break
        # If the anchor disappeared, journalctl can return surviving entries.
        break
for arg in args:
    if arg.startswith("_SYSTEMD_INVOCATION_ID="):
        entries = [entry for entry in entries if arg.endswith("=" + entry["_SYSTEMD_INVOCATION_ID"])]
if (state / "restart-on-journal-read").exists() or (
    "--cursor" in args and (state / "restart-on-post-cursor-read").exists()
):
    (state / "restarted").touch()
for entry in entries:
    print(json.dumps(entry) if "json" in args else entry["MESSAGE"])
'''
PW_DUMP = r'''#!/usr/bin/env bash
[ -f "$AA_STUB_DIR/pw-broken" ] && { echo not-json; exit 0; }
[ -f "$AA_STUB_DIR/pw-empty" ] && { echo '[]'; exit 0; }
if [ -f "$AA_STUB_DIR/hfp" ]; then profile=headset-head-unit; else profile=off; fi
printf '[{"type":"PipeWire:Interface:Device","info":{"props":{"device.api":"bluez5","api.bluez5.address":"%s"},"params":{"Profile":[{"name":"%s"}]}}}]\n' "$AA_STUB_ADDRESS" "$profile"
'''


class HfpLinkTool(unittest.TestCase):
    def setUp(self) -> None:
        self.dir = tempfile.TemporaryDirectory()
        self.stub = Path(self.dir.name)
        for name, body in (("busctl", BUSCTL), ("sudo", SUDO),
                           ("journalctl", JOURNALCTL), ("systemctl", SYSTEMCTL), ("pw-dump", PW_DUMP)):
            path = self.stub / name
            path.write_text(body)
            path.chmod(0o700)
        (self.stub / "connect").write_text("hfp")
        (self.stub / "disconnect").write_text("down")

    def tearDown(self) -> None:
        self.dir.cleanup()

    def run_tool(self, action: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ, PATH=f"{self.stub}:{os.environ['PATH']}", AA_STUB_DIR=str(self.stub),
                   AA_STUB_DEVICE=DEVICE, AA_STUB_ADDRESS=ADDRESS,
                   AA_STUB_INVOCATION=INVOCATION, AA_STUB_NEXT_INVOCATION=NEXT_INVOCATION,
                   AA_HFP_VERIFY_S="1",
                   XDG_RUNTIME_DIR=str(self.stub))
        result = subprocess.run(["bash", str(TOOL), action, "Test Phone"], env=env, text=True,
                                capture_output=True, timeout=30, check=False)
        self.assertNotIn(ADDRESS, result.stdout + result.stderr, "the tool printed an address")
        return result

    def calls(self) -> list[str]:
        path = self.stub / "calls"
        return path.read_text().splitlines() if path.exists() else []

    def test_connect_verified_by_cursor_in_same_second_even_when_pipewire_empty_or_broken(self) -> None:
        for pw_flag in ("pw-empty", "pw-broken"):
            with self.subTest(pw_flag=pw_flag):
                for p in ("pw-empty", "pw-broken", "hfp", "connected", "calls", "journal", "journalctl-args"):
                    (self.stub / p).unlink(missing_ok=True)
                # Pre-existing stale disconnected line before cursor; connect transition lands
                # immediately (same second) after the cursor.
                (self.stub / "journal").write_text(
                    f"src/service.c:change_state() 0x0: device {ADDRESS} "
                    "profile Hands-Free unit state changed: disconnecting -> disconnected (0)\n"
                )
                (self.stub / pw_flag).touch()
                result = self.run_tool("connect")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertTrue(result.stdout.startswith("HFP=up Connected=b true"), result.stdout)
                self.assertIn("source=journal", result.stdout)
                self.assertEqual(self.calls(), [f"ConnectProfile {HFP_AG}"])
                jargs = (self.stub / "journalctl-args").read_text()
                self.assertRegex(jargs, r"--(?:after-)?cursor s=[0-9a-f]{32};i=2;b=[0-9a-f]{32};"
                                 r"m=[0-9a-f]+;t=[0-9a-f]+;x=[0-9a-f]{16}")
                self.assertNotIn("--since", jargs)

    def test_connect_fails_unknown_when_cursor_unavailable(self) -> None:
        for flag in ("journal-unreadable", "journal-no-cursor"):
            with self.subTest(flag=flag):
                for p in ("journal-unreadable", "journal-no-cursor", "calls"):
                    (self.stub / p).unlink(missing_ok=True)
                (self.stub / flag).touch()
                result = self.run_tool("connect")
                self.assertEqual(result.returncode, 1)
                self.assertTrue(result.stdout.startswith("HFP=unknown"), result.stdout)
                self.assertIn("cursor", result.stderr)
                self.assertEqual(self.calls(), [])

    def test_connect_rejects_le_only_or_other_device_or_immediate_drop_or_stale_connected(self) -> None:
        for mode in ("le", "hfp-then-drop", "no-debug", "gateway-only", "hfp-bearer-down"):
            with self.subTest(mode=mode):
                for p in ("hfp", "connected", "calls", "journal"):
                    (self.stub / p).unlink(missing_ok=True)
                (self.stub / "pw-empty").touch()
                # Pre-cursor connected line for this device AND another device must not count.
                (self.stub / "journal").write_text(
                    f"src/service.c:change_state() 0xaaaa: device {ADDRESS} "
                    "profile Hands-Free unit state changed: connecting -> connected (0)\n"
                    f"src/service.c:change_state() 0xbbbb: device {OTHER_ADDRESS} "
                    "profile Hands-Free unit state changed: connecting -> connected (0)\n"
                )
                (self.stub / "connect").write_text(mode)
                result = self.run_tool("connect")
                self.assertEqual(result.returncode, 1)
                self.assertIn("no HFP profile", result.stderr)

    def test_connect_error_fails_with_error_name_only(self) -> None:
        (self.stub / "connect").write_text("fail")
        result = self.run_tool("connect")
        self.assertEqual(result.returncode, 1)
        self.assertIn("org.bluez.Error.Failed", result.stderr)

    def test_status_reports_up_down_and_unknown_with_parseable_prefix(self) -> None:
        (self.stub / "pw-empty").touch()
        (self.stub / "connected").write_text("b true")
        (self.stub / "journal").write_text(
            f"src/service.c:change_state() 0x1: device {ADDRESS} "
            "profile Hands-Free unit state changed: connecting -> connected (0)\n"
        )
        res_up = self.run_tool("status")
        self.assertEqual(res_up.returncode, 0, res_up.stderr)
        self.assertTrue(res_up.stdout.startswith("HFP=up Connected=b true"), res_up.stdout)

        with (self.stub / "journal").open("a") as fh:
            fh.write(
                f"src/service.c:change_state() 0x1: device {ADDRESS} "
                "profile Hands-Free unit state changed: disconnecting -> disconnected (0)\n"
            )
        res_down = self.run_tool("status")
        self.assertEqual(res_down.returncode, 0, res_down.stderr)
        self.assertTrue(res_down.stdout.startswith("HFP=down Connected=b true"), res_down.stdout)

        (self.stub / "journal").write_text("bluetoothd[1]: Started\n")
        res_nodbg = self.run_tool("status")
        self.assertEqual(res_nodbg.returncode, 0, res_nodbg.stderr)
        self.assertTrue(res_nodbg.stdout.startswith("HFP=unknown"), res_nodbg.stdout)
        self.assertIn("no-bluetoothd-change-state-lines", res_nodbg.stdout)

        (self.stub / "journal-unreadable").touch()
        res_unr = self.run_tool("status")
        self.assertEqual(res_unr.returncode, 0, res_unr.stderr)
        self.assertTrue(res_unr.stdout.startswith("HFP=unknown"), res_unr.stdout)
        self.assertIn("journal-unreadable", res_unr.stdout)

        (self.stub / "connected").write_text("b false")
        res_disc = self.run_tool("status")
        self.assertEqual(res_disc.returncode, 0, res_disc.stderr)
        self.assertTrue(res_disc.stdout.startswith("HFP=down Connected=b false"), res_disc.stdout)

    def test_disconnect_verified_by_post_cursor_journal_or_bearer_down(self) -> None:
        for mode, expected_prefix in (("down-keep-link", "HFP=down Connected=b true"),
                                      ("down-bearer-only", "HFP=down Connected=b false")):
            with self.subTest(mode=mode):
                for p in ("hfp", "connected", "calls", "journal"):
                    (self.stub / p).unlink(missing_ok=True)
                (self.stub / "pw-empty").touch()
                (self.stub / "connected").write_text("b true")
                (self.stub / "disconnect").write_text(mode)
                result = self.run_tool("disconnect")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertTrue(result.stdout.startswith(expected_prefix), result.stdout)

    def test_status_ignores_prior_daemon(self) -> None:
        (self.stub / "connected").write_text("b true")
        (self.stub / "prior-journal").write_text(
            f"change_state() device {ADDRESS} profile Hands-Free unit "
            "state changed: connecting -> connected (0)\n"
        )
        result = self.run_tool("status")
        self.assertEqual(result.returncode, 0)
        self.assertTrue(result.stdout.startswith("HFP=unknown"), result.stdout)

    def test_empty_post_cursor_window_has_own_reason(self) -> None:
        (self.stub / "connect").write_text("stuck-keep-link")
        result = self.run_tool("connect")
        self.assertEqual(result.returncode, 1)
        self.assertIn("empty-post-cursor-window", result.stderr)

    def test_status_rejects_evidence_if_daemon_restarts(self) -> None:
        (self.stub / "connected").write_text("b true")
        (self.stub / "journal").write_text(
            f"change_state() device {ADDRESS} profile Hands-Free unit "
            "state changed: connecting -> connected (0)\n"
        )
        (self.stub / "restart-on-journal-read").touch()
        result = self.run_tool("status")
        self.assertEqual(result.returncode, 0)
        self.assertTrue(result.stdout.startswith("HFP=unknown"), result.stdout)
        self.assertIn("bluetooth-invocation-changed", result.stdout)

    def test_vacuumed_cursor_rejects_surviving_profile_records(self) -> None:
        (self.stub / "journal").write_text(
            f"change_state() device {ADDRESS} profile Hands-Free unit "
            "state changed: disconnecting -> disconnected (0)\n"
        )
        (self.stub / "connect").write_text("vacuum-connected")
        result = self.run_tool("connect")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("journal-cursor-lost", result.stderr)

    def test_disconnect_rejects_lost_cursor_even_when_already_down(self) -> None:
        (self.stub / "connected").write_text("b true")
        (self.stub / "journal").write_text(
            f"change_state() device {ADDRESS} profile Hands-Free unit "
            "state changed: disconnecting -> disconnected (0)\n"
        )
        (self.stub / "disconnect").write_text("vacuum-disconnected")
        result = self.run_tool("disconnect")
        self.assertEqual(self.calls(), [f"DisconnectProfile {HFP_AG}"])
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("journal-cursor-lost", result.stderr)
        self.assertNotIn("HFP=down", result.stdout)

    def test_disconnect_ignores_prior_daemon_disconnected_transition(self) -> None:
        (self.stub / "connected").write_text("b true")
        (self.stub / "prior-journal").write_text(
            f"change_state() device {ADDRESS} profile Hands-Free unit "
            "state changed: disconnecting -> disconnected (0)\n"
        )
        (self.stub / "disconnect").write_text("stuck-keep-link")
        result = self.run_tool("disconnect")
        self.assertEqual(result.returncode, 1)
        self.assertIn("unverifiable", result.stderr)

    def test_disconnect_already_down_with_bearer_up_and_no_transition(self) -> None:
        for mode in ("stuck-keep-link", "no-debug", "stuck-connected"):
            with self.subTest(mode=mode):
                (self.stub / "calls").unlink(missing_ok=True)
                (self.stub / "connected").write_text("b true")
                (self.stub / "journal").write_text(
                    f"change_state() device {ADDRESS} profile Hands-Free unit "
                    "state changed: disconnecting -> disconnected (0)\n"
                )
                (self.stub / "disconnect").write_text(mode)
                result = self.run_tool("disconnect")
                self.assertEqual(self.calls(), [f"DisconnectProfile {HFP_AG}"])
                if mode in ("stuck-keep-link", "no-debug"):
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertTrue(result.stdout.startswith("HFP=down Connected=b true"), result.stdout)
                    self.assertIn("source=journal-already-down", result.stdout)
                else:
                    self.assertEqual(result.returncode, 1, result.stdout)
                    self.assertIn("HFP still active", result.stderr)

    def test_disconnect_rejects_old_daemon_evidence_after_restart(self) -> None:
        for mode in ("restart-keep-link", "down-keep-link"):
            with self.subTest(mode=mode):
                (self.stub / "restarted").unlink(missing_ok=True)
                (self.stub / "calls").unlink(missing_ok=True)
                (self.stub / "connected").write_text("b true")
                (self.stub / "journal").write_text(
                    f"change_state() device {ADDRESS} profile Hands-Free unit "
                    "state changed: disconnecting -> disconnected (0)\n"
                )
                (self.stub / "disconnect").write_text(mode)
                if mode == "down-keep-link":
                    # The original daemon logged a post-cursor disconnect, then restarted
                    # while the tool was reading that evidence.
                    (self.stub / "restart-on-post-cursor-read").touch()
                result = self.run_tool("disconnect")
                self.assertEqual(self.calls(), [f"DisconnectProfile {HFP_AG}"])
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("bluetooth-invocation-changed", result.stderr)
                self.assertNotIn("HFP=down", result.stdout)

    def test_disconnect_never_reports_down_when_journal_or_pipewire_unreadable(self) -> None:
        for flag in ("pw-broken", "journal-unreadable", "journal-no-cursor"):
            with self.subTest(flag=flag):
                for p in ("pw-broken", "journal-unreadable", "journal-no-cursor", "journal"):
                    (self.stub / p).unlink(missing_ok=True)
                (self.stub / "connected").write_text("b true")
                (self.stub / "hfp").touch()
                (self.stub / flag).touch()
                (self.stub / "disconnect").write_text("stuck-keep-link")
                result = self.run_tool("disconnect")
                self.assertEqual(result.returncode, 1)
                self.assertIn("unverifiable", result.stderr)

    def test_disconnect_that_leaves_hfp_connected_fails(self) -> None:
        (self.stub / "connected").write_text("b true")
        (self.stub / "disconnect").write_text("stuck-connected")
        result = self.run_tool("disconnect")
        self.assertEqual(result.returncode, 1)
        self.assertIn("HFP still active", result.stderr)

    def test_failed_disconnect_exits_nonzero(self) -> None:
        (self.stub / "connected").write_text("b true")
        (self.stub / "disconnect").write_text("fail")
        result = self.run_tool("disconnect")
        self.assertEqual(result.returncode, 1)
        self.assertIn("DisconnectProfile(HFP AG) failed", result.stderr)

    def test_already_down_is_success(self) -> None:
        (self.stub / "disconnect").write_text("notconnected")
        result = self.run_tool("disconnect")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(result.stdout.startswith("HFP=down"), result.stdout)

    def test_only_profile_scoped_calls(self) -> None:
        self.run_tool("connect")
        self.run_tool("disconnect")
        for call in self.calls():
            self.assertRegex(call, r"^(Connect|Disconnect)Profile 0000111f-")
            self.assertNotRegex(call, r"RemoveDevice|CancelPairing|^Connect |^Disconnect ")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]] + sys.argv[1:])
