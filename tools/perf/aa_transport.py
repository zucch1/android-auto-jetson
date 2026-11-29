#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Transport of a qualification session: wired (USB AOA) or wireless (Wi-Fi AP).

Shared by the drive smoke (tools/wired-qa/aa_drive_smoke.py) and the soak
collector (tools/perf/aa_projection_collect.py). Both judge a session with the
same criteria whatever its transport; this module only says how the session is
set up and what the record must say about its link.

Wired: the phone is on ``--port`` and the wired receiver drives it into AOA.
The workload resets the phone's USB to mtp before and after the run (the
existing #137 flow).

Wireless: ``aa-wireless-receiver`` admits the approved phone through the system
helper's AP and Bluetooth bootstrap; the harness never touches Wi-Fi, Bluetooth,
NetworkManager or the helper itself. The phone stays **USB-cabled** in MTP+adb
(never AOA) so adb runs directly over USB (`adb -s SERIAL`), and the helper's
AP firewall stays unchanged: the Jetson's own USB bus (sysfs,
``host_usb_evidence``) must show the phone with ``--phone-serial`` present and
no Google AOA device (18d1:2d00-2d05) on any port, before, during and after the
run (``phone_not_on_usb``, ``usb_in_aoa``, ``usb_state_unreadable``). Wireless
stages never run ``svc usb setFunctions``.

The phone adb drives must be the phone the receiver admitted under
``--phone-id``, so the harness does not assume "some station on the AP" is the
cabled phone. It takes the peer address of the receiver's own ESTABLISHED TCP
session (``receiver_session_peers``: the receiver process's socket inodes
matched in its ``/proc/PID/net/tcp``), requires exactly one such IPv4 peer and
that it is a station of the AP (DHCP lease or neighbour on the AP interface;
IPv4 only, MACs, the PSK and the SSID are never read into the record or
printed). The AP interface is given by the operator (``--ap-interface``): the
helper's ``ap.conf`` is root-only (0600) and sits beside the AP credentials, so
the harness never reads it. The harness then reads the phone's own ``wlan*``
IPv4 address(es) over ``adb -s SERIAL shell`` (``verify_phone_session``) and
binds only when the session peer is one of them. The chain is: the receiver
admits only ``--phone-id``'s stored wireless identity, the session socket's
peer is the phone holding that admitted session, and the cabled phone at
``--phone-serial`` owns that exact wlan IPv4 address. Anything else BLOCKS the
run (``adb_session_*``, ``adb_unreachable``, ``adb_phone_wlan_unreadable``,
``adb_phone_mismatch``). The same binding is verified again before teardown.
The phone's own link state (USB functions, Wi-Fi frequency/channel/RSSI,
Bluetooth) and battery/charging state (``phone_power`` from ``dumpsys battery``)
are read over ``adb -s SERIAL`` before and after the run.

A result records ``transport``. A gate asked for one transport refuses a record
of the other, and a record without the field is wired (every record before this
field existed came from the wired receiver).
"""
from __future__ import annotations

import ipaddress
import os
import re
import socket
import struct
import subprocess
from collections.abc import Callable, Iterable
from pathlib import Path

TRANSPORTS = ("wired", "wireless")
DEFAULT_TRANSPORT = "wired"
# /proc comm names (15 chars) of the receivers; any of them running blocks a run.
RECEIVER_COMMS = ("aa-wired-receiv", "aa-wireless-rec")
RECEIVER_BINARY = {"wired": "aa-wired-receiver", "wireless": "aa-wireless-receiver"}
# USB functions that mean the phone is in Android Open Accessory mode.
AOA_FUNCTIONS = ("accessory", "aoa")


def record_transport(record: dict) -> str:
    """The transport a result was measured on; a record without the field is wired."""
    value = record.get("transport", DEFAULT_TRANSPORT)
    return value if isinstance(value, str) else ""


def usb_functions(config: str | None) -> list[str] | None:
    """``sys.usb.config`` ("mtp,adb") as a list; None when it could not be read."""
    if not isinstance(config, str) or not config.strip():
        return None
    return [part for part in config.strip().split(",") if part]


def usb_in_aoa(functions: list[str] | None) -> bool | None:
    """True if AOA is among the functions, None when they are unknown."""
    if functions is None:
        return None
    return any(name in AOA_FUNCTIONS for name in functions)


def frequency_to_channel(mhz: int | None) -> int | None:
    """IEEE 802.11 channel of a 2.4/5/6 GHz centre frequency; None if unknown."""
    if not isinstance(mhz, int):
        return None
    if mhz == 2484:
        return 14
    if 2412 <= mhz <= 2472:
        return (mhz - 2407) // 5
    if 5160 <= mhz <= 5885:
        return (mhz - 5000) // 5
    if 5955 <= mhz <= 7115:
        return (mhz - 5950) // 5
    return None


_RSSI = re.compile(r"\bRSSI:\s*(-?\d+)")
_FREQUENCY = re.compile(r"\bFrequency:\s*(\d+)\s*MHz")


def parse_wifi_status(text: str | None) -> dict:
    """RSSI and frequency from ``adb shell cmd wifi status``; nothing identifying.

    Only the numbers are kept: SSID, BSSID and addresses are never recorded.
    The format is Android's WifiInfo.toString(); a value it does not show is null.
    """
    text = text or ""
    rssi, frequency = _RSSI.search(text), _FREQUENCY.search(text)
    mhz = int(frequency.group(1)) if frequency else None
    rssi_dbm = int(rssi.group(1)) if rssi else None
    if rssi_dbm is not None and not -127 < rssi_dbm <= 0:
        rssi_dbm = None  # Android reports -127 for "invalid"; anything else is not a reading
    return {"connected": ("is connected" in text.lower()) if text else None,
            "frequency_mhz": mhz, "channel": frequency_to_channel(mhz), "rssi_dbm": rssi_dbm}


def _stdout(result: object) -> str | None:
    if getattr(result, "returncode", 1) != 0:
        return None
    out = getattr(result, "stdout", None)
    return out if isinstance(out, str) else None


_USB_POWERED = re.compile(r"^\s*USB powered:\s*(true|false)\s*$", re.IGNORECASE | re.MULTILINE)
_BATTERY_LEVEL = re.compile(r"^\s*level:\s*(\d+)\s*$", re.MULTILINE)
_BATTERY_STATUS = re.compile(r"^\s*status:\s*(\d+)\s*$", re.MULTILINE)
_BATTERY_TEMP = re.compile(r"^\s*temperature:\s*(-?\d+)\s*$", re.MULTILINE)


def parse_battery_status(text: str | None) -> dict:
    """Battery/charging fields from ``adb shell dumpsys battery``; numbers/booleans only.

    Records ``usb_powered`` (bool), ``level`` (0-100), ``status`` (Android
    BatteryManager status code), and ``temperature_c`` (tenths of C converted
    to degrees C). Anything missing or out of range is null.
    """
    text = text or ""
    usb_match = _USB_POWERED.search(text)
    level_match = _BATTERY_LEVEL.search(text)
    status_match = _BATTERY_STATUS.search(text)
    temp_match = _BATTERY_TEMP.search(text)
    usb_powered = (usb_match.group(1).lower() == "true") if usb_match else None
    level = int(level_match.group(1)) if level_match else None
    if level is not None and not 0 <= level <= 100:
        level = None
    status = int(status_match.group(1)) if status_match else None
    if status is not None and status < 0:
        status = None
    temp_raw = int(temp_match.group(1)) if temp_match else None
    temperature_c = round(temp_raw / 10.0, 1) if temp_raw is not None and -400 <= temp_raw <= 1200 else None
    return {"usb_powered": usb_powered, "level": level, "status": status,
            "temperature_c": temperature_c}


def phone_power_snapshot(adb: Callable[..., object]) -> dict:
    """Battery/charging state read from the phone over ``adb -s SERIAL``."""
    return parse_battery_status(_stdout(adb("shell", "dumpsys", "battery")))


def phone_power_valid(reading: object) -> bool:
    """True when ``reading`` has valid typed numbers/booleans for all battery fields."""
    if not isinstance(reading, dict):
        return False
    return (isinstance(reading.get("usb_powered"), bool)
            and type(reading.get("level")) is int and 0 <= reading["level"] <= 100
            and type(reading.get("status")) is int and reading["status"] >= 0
            and isinstance(reading.get("temperature_c"), (int, float))
            and not isinstance(reading.get("temperature_c"), bool))


def link_snapshot(adb: Callable[..., object]) -> dict:
    """What the phone says about its links, read over adb (read-only).

    ``usb_functions`` (and ``usb_aoa``) from ``getprop sys.usb.config``; Wi-Fi
    frequency, channel and RSSI from ``cmd wifi status``; ``bluetooth_on`` from
    ``settings get global bluetooth_on``. Anything that cannot be read is null.
    """
    functions = usb_functions(_stdout(adb("shell", "getprop", "sys.usb.config")))
    wifi = parse_wifi_status(_stdout(adb("shell", "cmd", "wifi", "status")))
    bluetooth = (_stdout(adb("shell", "settings", "get", "global", "bluetooth_on")) or "").strip()
    return {"usb_functions": functions, "usb_aoa": usb_in_aoa(functions), "wifi": wifi,
            "bluetooth_on": {"1": True, "0": False}.get(bluetooth)}


# ---- Receiver diagnostics --------------------------------------------------

def diag_kind(event: dict) -> str | None:
    """The diagnostic kind of a receiver line, bare or wrapped; None if it is no diagnostic.

    The wired receiver wraps diagnostics as ``{"event":"diag","kind":...}``; the
    wireless receiver on main prints the serializer's bare object
    ``{"kind":...,"session":N,"mono_ns":...}`` (PR #163 adds the wrapper there).
    """
    kind = event.get("kind")
    if not isinstance(kind, str):
        return None
    if event.get("event") == "diag" or "event" not in event:
        return kind
    return None


# ---- Jetson-side USB evidence (cabled in non-AOA mode) ----------------------

GOOGLE_VID = "18d1"
AOA_PIDS = frozenset(f"2d0{n}" for n in range(6))  # 18d1:2d00-2d05, every AOA mode
USB_DEVICES = Path("/sys/bus/usb/devices")


def _read(path: Path) -> str | None:
    try:
        return path.read_text().strip()
    except OSError:
        return None


def host_usb_evidence(phone_serial: str, root: Path | None = None) -> dict:
    """Whether the Jetson sees the phone, or any AOA device, on its USB bus.

    Read-only sysfs. ``readable`` is False when the bus cannot be listed; then
    both answers are unknown (None) and the run is BLOCKED (fail closed).
    The serial is compared, never recorded here.
    """
    root = USB_DEVICES if root is None else root
    try:
        devices = [entry for entry in root.iterdir() if (entry / "idVendor").exists()]
    except OSError:
        return {"readable": False, "phone_attached": None, "aoa_attached": None}
    phone = aoa = False
    for device in devices:
        vendor, product = _read(device / "idVendor"), _read(device / "idProduct")
        if vendor == GOOGLE_VID and product in AOA_PIDS:
            aoa = True
        if phone_serial and _read(device / "serial") == phone_serial:
            phone = True
    return {"readable": True, "phone_attached": phone, "aoa_attached": aoa}


def host_usb_refusal(evidence: dict | None) -> str | None:
    """Distinct named refusal when host USB does not show cabled phone without AOA, or None.

    - ``usb_state_unreadable``: sysfs could not be read or a field is missing/non-bool;
    - ``usb_in_aoa``: a Google AOA device (18d1:2d00-2d05) is present on any port;
    - ``phone_not_on_usb``: the phone with ``--phone-serial`` is not present on USB.
    """
    if not isinstance(evidence, dict) or evidence.get("readable") is not True:
        return "usb_state_unreadable"
    aoa = evidence.get("aoa_attached")
    phone = evidence.get("phone_attached")
    if not isinstance(aoa, bool) or not isinstance(phone, bool):
        return "usb_state_unreadable"
    if aoa:
        return "usb_in_aoa"
    if not phone:
        return "phone_not_on_usb"
    return None


# ---- AP session peer verification against cabled USB adb --------------------

NM_LEASES = "/var/lib/NetworkManager/dnsmasq-{interface}.leases"
_INTERFACE = re.compile(r"[A-Za-z0-9_.-]{1,15}")
# Non-DFS UNII-1 channels aa-wireless-receiver and the helper accept (--ap-channel).
AP_CHANNELS = (36, 40, 44, 48)
DEFAULT_AP_CHANNEL = 36

# Wireless startup budget derived from the receiver's admission, bootstrap,
# post-TCP negotiation, helper RPC bounds, and collector polling/probe allowances:
# - tools/wireless-receiver/Runtime.hpp:228: per-attempt admission deadline = 15 s
#   (`attempt_until = Clock::now() + std::chrono::seconds{15}`).
# - tools/wireless-receiver/Runtime.hpp:35,207,242: retry backoff starts at
#   250 ms and doubles up to a 5 s cap (`std::chrono::milliseconds{5000}`).
# - tools/wireless-receiver/Runtime.hpp:251: an observed bootstrap is held to its
#   own deadline instead of expiring with `attempt_until`.
# - include/aa/app/HandoffEligibility.hpp:45,47: bootstrap allowance = 40 s
#   (`bootstrap{40'000}` since #170) + 5 s TCP connect (`connect{5'000}`).
# - src/app/WirelessLink.cpp:58,84,143-146: post-TCP negotiation phase = 10 s
#   (`phases.negotiate = core::Milliseconds{10'000}`) before ACTIVE.
# - src/helper/BusClient.cpp:21,104,176,184 & tools/wireless-receiver/Runtime.hpp:213-258:
#   helper RPCs per admission (`reconnect`, `ap_status`, `acquire_ap`, expiry
#   `bootstrap_wait`) are each 1 s bounded (4 s per admission * 2 = 8 s).
# - tools/perf/aa_projection_collect.py:1318: ready poll interval = 5 s.
# - tools/perf/aa_projection_collect.py:359,1341: one display probe / xrandr
#   fallback = 5 s.
# - Documented safety margin = 12 s covering active-loop polling up to 5 s
#   (aa_projection_collect.py:1370), synchronous retirement settlement
#   (src/app/HandoffEligibility.cpp:212), and scheduling jitter.
# Total derived lower bound = 15 + 5 + 15 + 40 + 5 + 10 + 8 + 5 + 5 + 12 = 120 s
# (extendable via --startup-timeout-seconds, not an exact worst case).
WIRELESS_ADMISSION_ATTEMPT_S = 15
WIRELESS_BACKOFF_CAP_S = 5
WIRELESS_BOOTSTRAP_S = 40
WIRELESS_CONNECT_S = 5
WIRELESS_NEGOTIATION_S = 10
WIRELESS_HELPER_RPC_S = 1
WIRELESS_ADMISSION_HELPER_S = 4 * WIRELESS_HELPER_RPC_S
WIRELESS_READY_POLL_S = 5
WIRELESS_DISPLAY_PROBE_S = 5
WIRELESS_STARTUP_MARGIN_S = 12
WIRELESS_STARTUP_BUDGET_S = (
    WIRELESS_ADMISSION_ATTEMPT_S
    + WIRELESS_BACKOFF_CAP_S
    + WIRELESS_ADMISSION_ATTEMPT_S
    + WIRELESS_BOOTSTRAP_S
    + WIRELESS_CONNECT_S
    + WIRELESS_NEGOTIATION_S
    + 2 * WIRELESS_ADMISSION_HELPER_S
    + WIRELESS_READY_POLL_S
    + WIRELESS_DISPLAY_PROBE_S
    + WIRELESS_STARTUP_MARGIN_S
)


def valid_interface(name: object) -> bool:
    """A plausible Linux interface name (``--ap-interface``), never a path or option."""
    return isinstance(name, str) and not name.startswith(("-", ".")) and bool(_INTERFACE.fullmatch(name))


def _ipv4s(tokens: Iterable[str]) -> list[str]:
    out = []
    for token in tokens:
        try:
            address = ipaddress.IPv4Address(token)
        except ValueError:
            continue
        if address.is_private and str(address) not in out:
            out.append(str(address))
    return out


def ap_station_addresses(interface: str, leases_text: str | None, neigh_text: str | None) -> list[str]:
    """IPv4 addresses of the AP's stations: DHCP leases first, then reachable neighbours.

    Lease lines are ``expiry MAC IP host client-id``; only field 3 is kept.
    Neighbour lines are ``IP lladdr MAC STATE``; only the address of a
    non-FAILED entry is kept. MACs are never returned.
    """
    leases = _ipv4s(line.split()[2] for line in (leases_text or "").splitlines()
                    if len(line.split()) >= 3)
    neigh = _ipv4s(line.split()[0] for line in (neigh_text or "").splitlines()
                   if line.split() and line.split()[-1] not in ("FAILED", "INCOMPLETE"))
    return leases + [address for address in neigh if address not in leases]


def read_ap_stations(interface: str | None,
                     run: Callable[..., subprocess.CompletedProcess] = subprocess.run) -> list[str]:
    """Read the lease file and ``ip -4 neigh show dev IFACE`` (read-only)."""
    if not interface:
        return []
    leases = _read(Path(NM_LEASES.format(interface=interface)))  # module attribute: test seam
    try:
        neigh = run(["ip", "-4", "neigh", "show", "dev", interface], capture_output=True,
                    text=True, timeout=5).stdout
    except (OSError, subprocess.SubprocessError):
        neigh = None
    return ap_station_addresses(interface, leases, neigh)


PROC = Path("/proc")
_SOCKET_LINK = re.compile(r"socket:\[(\d+)\]")
_TCP_ESTABLISHED = "01"


def _proc_address(hex_address: str) -> str | None:
    """The IPv4 address of a /proc/net/tcp{,6} ``ADDR:PORT`` field (host byte order words)."""
    address = hex_address.split(":")[0]
    if len(address) not in (8, 32):
        return None
    try:
        raw = b"".join(struct.pack("=I", int(address[i:i + 8], 16)) for i in range(0, len(address), 8))
    except ValueError:
        return None
    if len(raw) == 4:
        return socket.inet_ntop(socket.AF_INET, raw)
    if len(raw) == 16:
        address6 = ipaddress.IPv6Address(raw)
        # A native IPv6 peer is returned as such, never dropped: the caller
        # must not mistake "one IPv4 peer and one IPv6 peer" for one peer.
        return str(address6.ipv4_mapped or address6)
    return None


def receiver_session_peers(pid: int, proc: Path | None = None) -> list[str] | None:
    """IPv4 peers of the ESTABLISHED TCP sockets process ``pid`` owns; None if unreadable.

    Read-only procfs: the socket inodes of ``/proc/PID/fd`` matched against
    ``/proc/PID/net/tcp`` and ``tcp6`` (the process's own network namespace).
    The receiver's only TCP sockets are its Android Auto session (its IPC and
    the helper are Unix sockets), so its peer is the admitted phone.
    """
    proc = PROC if proc is None else proc  # module attribute: test seam
    base = proc / str(pid)
    try:
        inodes = set()
        for entry in (base / "fd").iterdir():
            try:
                match = _SOCKET_LINK.fullmatch(os.readlink(entry))
            except OSError:
                continue
            if match:
                inodes.add(match.group(1))
    except OSError:
        return None
    peers: list[str] = []
    for table in ("tcp", "tcp6"):
        try:
            lines = (base / "net" / table).read_text().splitlines()[1:]
        except FileNotFoundError:
            if table == "tcp6":
                continue  # a kernel without IPv6 has no tcp6 table
            return None
        except OSError:
            return None  # an unreadable table is not an empty one
        for line in lines:
            fields = line.split()
            if len(fields) < 10 or fields[3] != _TCP_ESTABLISHED or fields[9] not in inodes:
                continue
            peer = _proc_address(fields[2])
            if peer is None:
                return None  # a session socket we cannot decode: unknown, not absent
            if peer not in peers:
                peers.append(peer)
    return peers


def session_candidate(peers: list[str] | None, stations: list[str]) -> tuple[str | None, str | None]:
    """The one address adb may bind: the receiver session's peer, if it is an AP station.

    (address, None) or (None, reason): ``adb_session_unreadable`` (procfs could
    not be read), ``adb_session_peer_unknown`` (no established session socket),
    ``adb_session_ambiguous`` (more than one peer, or any native IPv6 peer: the
    AP hands out IPv4 only, so an IPv6 session cannot be tied to a station),
    ``adb_session_not_on_ap`` (the peer is no station of the helper's AP).
    """
    if peers is None:
        return None, "adb_session_unreadable"
    if not peers:
        return None, "adb_session_peer_unknown"
    if len(peers) > 1 or any(":" in peer for peer in peers):
        return None, "adb_session_ambiguous"
    if peers[0] not in stations:
        return None, "adb_session_not_on_ap"
    return peers[0], None


def link_gap(link: object) -> str | None:
    """Why a wireless link record does not prove a cabled, AP-bound session; None if it does.

    The record must show:
    - ``phone_usb_cabled`` is True (explicit cabled-phone marker; refuses old records);
    - ``adb_bound`` and ``adb_bound_after`` are True (the receiver's sole AP session
      peer matched one of the phone's own wlan IPv4 addresses over USB adb both after
      active and before teardown);
    - ``phone_power`` before and after carry valid battery/charging readings;
    - ``host_usb`` was readable with the phone present and no AOA device before,
      at every sample during (at least one), and after the run.
    Shared by the drive smoke's soak gate, the perf reporter, and the qualification checker.
    """
    if not isinstance(link, dict):
        return "wireless_link_unrecorded"
    if link.get("phone_usb_cabled") is not True:
        return "wireless_usb_cabled_unrecorded"
    if link.get("adb_bound") is not True:
        return "wireless_adb_unbound"
    if link.get("adb_bound_after") is not True:
        return "wireless_adb_unbound_after"
    power = link.get("phone_power")
    if not isinstance(power, dict):
        return "wireless_phone_power_unrecorded"
    for moment in ("before", "after"):
        if not phone_power_valid(power.get(moment)):
            return f"wireless_phone_power_{moment}_unrecorded"
    host = link.get("host_usb")
    if not isinstance(host, dict) or not isinstance(host.get("during"), list) or not host["during"]:
        return "wireless_host_usb_unrecorded"
    for moment, evidence in ([("before", host.get("before"))] + [("during", e) for e in host["during"]]
                             + [("after", host.get("after"))]):
        refusal = host_usb_refusal(evidence)
        if refusal:
            return f"wireless_{refusal}_{moment}"
    return None


_WLAN_IFACE = re.compile(r"wlan\d+")
_IP_ONELINE = re.compile(r"^\s*\d+:\s+([A-Za-z0-9_.-]+)(?:@\S+)?\s+inet\s+(\d+(?:\.\d+){3})(?:/\d+)?\b")
_IP_HEADER = re.compile(r"^\s*\d+:\s+([A-Za-z0-9_.-]+?)(?:@[^:\s]+)?:\s")
_IP_INET = re.compile(r"^\s+inet\s+(\d+(?:\.\d+){3})(?:/\d+)?\b")


def parse_wlan_ipv4_addresses(text: str | None) -> list[str]:
    """Private IPv4 addresses on the phone's ``wlan*`` interfaces from ``ip -4 [-o] addr show``.

    Accepts both one-line (``ip -4 -o addr show``) and multi-line (``ip -4 addr show``)
    iproute2 output. Ignores non-wlan interfaces (lo, rmnet, rndis, swlan, tun, etc.),
    loopback, link-local and non-private addresses. Empty or unparsable input returns ``[]``.
    """
    if not isinstance(text, str) or not text.strip():
        return []
    found: list[str] = []
    current_iface: str | None = None
    for line in text.splitlines():
        oneline = _IP_ONELINE.match(line)
        if oneline:
            current_iface = None
            iface, candidate = oneline.group(1), oneline.group(2)
        else:
            header = _IP_HEADER.match(line)
            if header:
                current_iface = header.group(1)
                continue
            inet = _IP_INET.match(line) if current_iface else None
            if not inet:
                continue
            iface, candidate = current_iface, inet.group(1)
        if not _WLAN_IFACE.fullmatch(iface):
            continue
        try:
            address = ipaddress.IPv4Address(candidate)
        except ValueError:
            continue
        if (address.is_private and not address.is_loopback and not address.is_link_local
                and not address.is_unspecified and str(address) not in found):
            found.append(str(address))
    return found


def verify_phone_session(peer: str, adb: Callable[..., object]) -> tuple[bool, str | None]:
    """Verify over USB ``adb -s SERIAL`` that the phone's wlan IPv4 owns ``peer``.

    ``adb(*args)`` runs one bounded ``adb -s SERIAL`` command. Returns
    ``(True, None)`` when ``peer`` is among the phone's ``wlan*`` IPv4
    addresses, else ``(False, reason)``:
    - ``adb_unreachable``: the adb shell command failed (nonzero exit);
    - ``adb_phone_wlan_unreadable``: empty or unparsable wlan IPv4 output;
    - ``adb_phone_mismatch``: wlan IPv4 addresses were read, but none is ``peer``.
    """
    result = adb("shell", "ip", "-4", "-o", "addr", "show")
    if getattr(result, "returncode", 1) != 0:
        return False, "adb_unreachable"
    addresses = parse_wlan_ipv4_addresses(_stdout(result))
    if not addresses:
        return False, "adb_phone_wlan_unreadable"
    if peer not in addresses:
        return False, "adb_phone_mismatch"
    return True, None
