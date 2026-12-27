# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/helper/bluez_runtime.py build/host-dev
from __future__ import annotations
import json
import socket
import sys
import threading
from gi.repository import Gio, GLib
from bluez_profile_mock import AA, HFP, ADAPTER, DEVICE, OTHER, ROOT, FLAGS, ProfileSockets

def connect(address: str) -> Gio.DBusConnection:
    return Gio.DBusConnection.new_for_address_sync(
        address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
        None, None,
    )


class MockBluez(ProfileSockets):
    def __init__(self, address: str) -> None:
        self.bus = connect(address)
        self.rogue = connect(address)
        self.helper = ""
        self.paired = False
        self.bonded = False
        self.multiple = False
        self.present = True
        self.observed_device = DEVICE
        self.fail_remove = False
        # Extra helper-named bonds (path -> address) and a RemoveDevice delay seam, so one test can
        # hold several bonds whose removal is slow and failing while another phone enrols (#118).
        self.extras: dict[str, str] = {}
        # Extra bonds with a Bluetooth link (Device1.Connected true), for several-bond selection (#244).
        self.extra_links: set[str] = set()
        self.remove_delay_ms = 0
        self.disconnect_delay_ms = 0
        self.remove_attempts = 0
        self.device_info = None
        self.registered_extras: set[str] = set()
        # The last inventory with extras: hundreds of them take Python longer to build on a slow host
        # than the helper waits (150 ms), so an "extra-" command builds the answer before it returns.
        self.built: tuple[object, GLib.Variant] | None = None
        self.hide_extras = False
        self.fail_set = False
        self.fail_unregister = False
        self.slow_inventory = False
        self.fail_inventory = False
        self.owner_during_inventory = False
        self.removed: list[str] = []
        self.disconnected: list[str] = []
        # Every org.bluez.Device1 / Adapter1 method call that reaches the mock's connection, logged
        # at message ingress (a connection filter, so also calls to unregistered object paths):
        # "<interface>.<member> <full path> [<string args>]". The helper never pages or
        # disconnects the phone: infotainment owns its HFP link (#160).
        self.ingress: list[str] = []
        self.ingress_lock = threading.Lock()
        self.connected = False  # the primary device's Device1.Connected (any Bluetooth link)
        self.cancel_unpaired = 0
        self.cancel_calls = 0
        self.properties = {"Pairable": True, "Discoverable": True}
        self.profile: list[str] = []
        self.profile_senders: dict[str, str] = {}
        self.fail_register: set[str] = set()
        self.late_register: set[str] = set()
        self.timeout_register: set[str] = set()
        self.register_attempts = {AA: 0, HFP: 0}
        self.unregister_attempts = 0
        # A phone's connection waits on the listening RFCOMM socket, not yet accepted by bluetoothd.
        # Closing the listener then deadlocks kernel 6.8 (#535, #544), so the mock counts it.
        self.connecting = False
        self.closed_while_connecting = 0
        self.default_agent = False
        self.comparison_result = "pending"
        xml = """<node>
<interface name="org.freedesktop.DBus.ObjectManager"><method name="GetManagedObjects"><arg type="a{oa{sa{sv}}}" direction="out"/></method></interface>
<interface name="org.bluez.ProfileManager1"><method name="RegisterProfile"><arg type="o" direction="in"/><arg type="s" direction="in"/><arg type="a{sv}" direction="in"/></method><method name="UnregisterProfile"><arg type="o" direction="in"/></method></interface>
<interface name="org.bluez.AgentManager1"><method name="RegisterAgent"><arg type="o" direction="in"/><arg type="s" direction="in"/></method><method name="RequestDefaultAgent"><arg type="o" direction="in"/></method><method name="UnregisterAgent"><arg type="o" direction="in"/></method></interface>
<interface name="org.freedesktop.DBus.Properties"><method name="Set"><arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="v" direction="in"/></method></interface>
<interface name="org.bluez.Adapter1"><method name="RemoveDevice"><arg type="o" direction="in"/></method></interface>
<interface name="org.bluez.Device1"><method name="CancelPairing"/><method name="Disconnect"/><method name="Connect"/><method name="ConnectProfile"><arg type="s" direction="in"/></method><method name="DisconnectProfile"><arg type="s" direction="in"/></method></interface>
</node>"""
        self.bus.add_filter(self.record_ingress)
        # bluetoothd's ext_exited: a profile owner leaving the bus loses its sockets (#161).
        self.bus.signal_subscribe("org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
            "/org/freedesktop/DBus", None, Gio.DBusSignalFlags.NONE, self.owner_changed)
        info = Gio.DBusNodeInfo.new_for_xml(xml)
        self.device_info = info.interfaces[5]
        for index, path in enumerate(["/", "/org/bluez", "/org/bluez", ADAPTER, ADAPTER, DEVICE]):
            self.bus.register_object(path, info.interfaces[index], self.method, None, None)
        self.name("RequestName", GLib.Variant("(su)", ("org.bluez", 0)))

    def record_ingress(self, _bus: Gio.DBusConnection, message: Gio.DBusMessage, incoming: bool) -> Gio.DBusMessage:
        interface = message.get_interface() or ""
        if incoming and message.get_message_type() == Gio.DBusMessageType.METHOD_CALL and \
                interface in ("org.bluez.Device1", "org.bluez.Adapter1"):
            body = message.get_body()
            strings = [str(v) for v in (body.unpack() if body is not None else ()) if isinstance(v, str)]
            entry = " ".join([f"{interface}.{message.get_member()}", message.get_path() or ""] + strings)
            with self.ingress_lock:
                self.ingress.append(entry)
        return message

    def owner_changed(self, _bus: Gio.DBusConnection, _sender: str, _path: str, _interface: str,
                      _signal: str, args: GLib.Variant) -> None:
        name, _old, new = args.unpack()
        if new or not name.startswith(":"):
            return
        for uuid, sender in list(self.profile_senders.items()):
            if sender == name:
                # BlueZ drops the profile with its owner.
                del self.profile_senders[uuid]
                if uuid in self.profile:
                    self.profile.remove(uuid)
                    self.closed_while_connecting += self.connecting
                self.drop_daemon(uuid == HFP)

    def name(self, method: str, args: GLib.Variant) -> None:
        self.bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                           method, args, None, FLAGS, 1000, None)

    @staticmethod
    def extra(index: int) -> tuple[str, str]:
        address = f"02:00:00:00:{1 + index // 256:02X}:{index % 256:02X}"
        return ADAPTER + "/dev_" + address.replace(":", "_"), address

    def inventory(self) -> GLib.Variant:
        key = (self.observed_device, self.present, self.multiple, self.paired, self.bonded, self.connected,
               self.hide_extras, tuple(self.extras), frozenset(self.extra_links))
        if self.built is None or self.built[0] != key:
            self.built = (key, self.build_inventory())
        return self.built[1]

    def build_inventory(self) -> GLib.Variant:
        objects = {ADAPTER: {"org.bluez.Adapter1": {"Address": GLib.Variant("s", "02:00:00:00:00:AA")}}}
        paths = ([self.observed_device] if self.present else []) + ([OTHER] if self.multiple else [])
        for path in paths:
            objects[path] = {"org.bluez.Device1": {
                "Address": GLib.Variant("s", "02:00:00:00:00:01" if path == DEVICE else "02:00:00:00:00:02"),
                "AddressType": GLib.Variant("s", "public"), "Adapter": GLib.Variant("o", ADAPTER),
                "Paired": GLib.Variant("b", self.paired),
                "Bonded": GLib.Variant("b", self.bonded),
                "Connected": GLib.Variant("b", self.connected and path == DEVICE),
            }}
        for path, address in ({} if self.hide_extras else self.extras).items():
            objects[path] = {"org.bluez.Device1": {
                "Address": GLib.Variant("s", address), "AddressType": GLib.Variant("s", "public"),
                "Adapter": GLib.Variant("o", ADAPTER), "Paired": GLib.Variant("b", True),
                "Bonded": GLib.Variant("b", True), "Connected": GLib.Variant("b", path in self.extra_links),
            }}
        return GLib.Variant("(a{oa{sa{sv}}})", (objects,))

    def method(self, _bus: Gio.DBusConnection, sender: str, _path: str, _interface: str,
               method: str, args: GLib.Variant, invocation: Gio.DBusMethodInvocation) -> None:
        match method:
            case "GetManagedObjects":
                if not self.helper:
                    self.helper = sender
                if self.fail_inventory:
                    invocation.return_dbus_error("org.bluez.Error.Failed", "fixture inventory failure")
                    return
                if self.owner_during_inventory:
                    self.owner_during_inventory = False
                    self.name("ReleaseName", GLib.Variant("(s)", ("org.bluez",)))
                if self.slow_inventory:
                    def delayed() -> bool:
                        invocation.return_value(self.inventory())
                        return False
                    GLib.timeout_add(500, delayed)
                    return
                invocation.return_value(self.inventory())
                return
            case "Set":
                if self.fail_set:
                    invocation.return_dbus_error("org.bluez.Error.Failed", "fixture Set failure")
                    return
                _, prop, value = args.unpack()
                self.properties[prop] = value
            case "RegisterProfile":
                path, uuid, options = args.unpack()
                assert (uuid, path, options["Channel"]) == (AA, ROOT + "/aa_profile", 8)
                assert options["Role"] == "server"
                assert options["RequireAuthentication"] and options["RequireAuthorization"]
                assert not options["AutoConnect"]
                self.helper = sender
                self.register_attempts[uuid] += 1
                if uuid in self.profile:
                    if uuid in self.timeout_register:
                        invocation.return_dbus_error("org.bluez.Error.Timeout", "fixture RegisterProfile retry timeout")
                        return
                    previous = self.profile_senders[uuid]
                    alive = self.bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus",
                        "org.freedesktop.DBus", "NameHasOwner", GLib.Variant("(s)", (previous,)),
                        None, FLAGS, 1000, None).unpack()[0]
                    if alive:
                        invocation.return_dbus_error("org.bluez.Error.AlreadyExists", "profile already registered")
                        return
                    self.profile.remove(uuid)
                if uuid in self.fail_register:
                    invocation.return_dbus_error("org.bluez.Error.Failed", "fixture RegisterProfile failure")
                    return
                self.profile.append(uuid)
                self.profile_senders[uuid] = sender
                if uuid in self.late_register:
                    self.late_register.remove(uuid)
                    invocation.return_dbus_error("org.bluez.Error.Timeout", "fixture late successful registration")
                    return
            case "RequestDefaultAgent":
                self.default_agent = True
            case "RegisterAgent":
                assert args.unpack() == (ROOT + "/aa_agent", "DisplayYesNo")
            case "RemoveDevice":
                self.remove_attempts += 1
                target = args.unpack()[0]
                def finish() -> bool:
                    if self.fail_remove:
                        invocation.return_dbus_error("org.bluez.Error.Failed", "fixture RemoveDevice failure")
                        return False
                    self.removed.append(target)
                    if target in self.extras:
                        del self.extras[target]
                    else:
                        self.present = False
                        self.paired = False
                    invocation.return_value(None)
                    return False
                if self.remove_delay_ms:
                    GLib.timeout_add(self.remove_delay_ms, finish)
                else:
                    finish()
                return
            case "UnregisterProfile":
                self.unregister_attempts += 1
                if self.fail_unregister:
                    invocation.return_dbus_error("org.bluez.Error.Timeout", "fixture UnregisterProfile failure")
                    return
                uuid = HFP if args.unpack()[0] == ROOT + "/hfp_ag_profile" else AA
                if uuid in self.profile:
                    self.profile.remove(uuid)
                    self.closed_while_connecting += self.connecting
                self.profile_senders.pop(uuid, None)
                self.drop_daemon(uuid == HFP)
            case "Disconnect":
                self.disconnected.append(_path)
                if self.disconnect_delay_ms:
                    GLib.timeout_add(self.disconnect_delay_ms, lambda: (invocation.return_value(None), False)[1])
                    return
            case "Connect" | "ConnectProfile" | "DisconnectProfile":
                pass  # logged at ingress; answered so a regression fails on the log, not a timeout
            case "CancelPairing":
                self.cancel_calls += 1
                # BlueZ answers CancelPairing without an in-flight Pair() with MGMT Unpair Device.
                if self.paired:
                    self.cancel_unpaired += 1
                self.paired = False
                self.bonded = False
            case "UnregisterAgent":
                pass
            case _:
                invocation.return_dbus_error("org.bluez.Error.NotSupported", "fixture method")
                return
        invocation.return_value(None)

    def callback(self, command: str) -> str:
        words = command.split()
        member = words[0]
        bus = self.rogue if "rogue" in words else self.bus
        device = OTHER if "wrong" in words else DEVICE
        interface = "org.bluez.Agent1"
        path = ROOT + "/aa_agent"
        params = GLib.Variant("(o)", (device,))
        if "hfp" in words or "aa-profile" in words:
            interface = "org.bluez.Profile1"
            path = ROOT + ("/hfp_ag_profile" if "hfp" in words else "/aa_profile")
        match member:
            case "AuthorizeService":
                interface, path = "org.bluez.Agent1", ROOT + "/aa_agent"
                uuid = HFP if "hfp" in words else AA
                if "audio" in words: uuid = "0000110b-0000-1000-8000-00805f9b34fb"
                if "ag" in words: uuid = "0000111f-0000-1000-8000-00805f9b34fb"
                params = GLib.Variant("(os)", (device, uuid))
            case "RequestDisconnection" | "NewConnection":
                interface = "org.bluez.Profile1"
                path = ROOT + ("/hfp_ag_profile" if "hfp" in words else "/aa_profile")
            case "Cancel" | "Release":
                params = None
            case "RequestAuthorization" | "RequestPinCode" | "RequestPasskey":
                pass
            case "RequestConfirmation":
                params = GLib.Variant("(ou)", (device, 1000000 if "overflow" in words else 42))
            case _:
                raise AssertionError(command)
        try:
            if member == "NewConnection":
                self.deliver(bus, path, words)
            else:
                if member == "Release" and interface == "org.bluez.Profile1" and bus is self.bus:
                    self.profile.remove(HFP if "hfp" in words else AA)
                bus.call_sync(self.helper, path, interface, member, params, None, FLAGS,
                              70000 if member == "RequestConfirmation" else 2000, None)
            return "allowed"
        except GLib.Error as error:
            assert "org.bluez.Error.Rejected" in str(error), str(error)
            return "rejected"

    def command(self, text: str) -> str:
        if text.startswith("hfp-wire-"):
            return self.hfp_wire(text)
        if text == "ingress":
            with self.ingress_lock:
                return ";".join(self.ingress)
        if text in ("link-up", "link-down"):
            # The link state inventory reports, without a PropertiesChanged signal.
            self.connected = text == "link-up"
            return "ok"
        if text.startswith("slow-remove ") or text.startswith("slow-disconnect "):
            # Delays (ms) for RemoveDevice or Device1.Disconnect replies, for the cleanup deadline (#118).
            name, value = text.split()
            setattr(self, "remove_delay_ms" if name == "slow-remove" else "disconnect_delay_ms", int(value))
            return "ok"
        if text.startswith("extra-bonds "):
            for index in range(int(text.split()[1])):
                path, address = self.extra(index)
                if path not in self.registered_extras:
                    self.bus.register_object(path, self.device_info, self.method, None, None)
                    self.registered_extras.add(path)
                self.extras[path] = address
            self.inventory()
            return "ok"
        if text.split()[0] in ("extra-link", "extra-unlink", "extra-drop", "extra-recreate", "extra-connected-false"):
            # extra-<op> <index>: one extra bond's link goes up or down (inventory only), goes down
            # with BlueZ's PropertiesChanged signal, it leaves the inventory, or BlueZ replaces its
            # object (InterfacesRemoved, still listed) (#244).
            name, index = text.split()
            path = self.extra(int(index))[0]
            if name == "extra-link": self.extra_links.add(path)
            elif name == "extra-unlink": self.extra_links.discard(path)
            elif name == "extra-drop": self.extras.pop(path, None)
            elif name == "extra-connected-false":
                self.extra_links.discard(path)
                self.bus.emit_signal(None, path, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                    GLib.Variant("(sa{sv}as)", ("org.bluez.Device1", {"Connected": GLib.Variant("b", False)}, [])))
            else:
                self.bus.emit_signal(None, "/", "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved",
                                     GLib.Variant("(oas)", (path, ["org.bluez.Device1"])))
            self.inventory()
            return "ok"
        if text.startswith("comparison-start"):
            self.comparison_result = "pending"
            callback = text.replace("comparison-start", "RequestConfirmation", 1)
            def compare() -> None:
                self.comparison_result = self.callback(callback)
            threading.Thread(target=compare, daemon=True).start()
            return "ok"
        if text == "comparison-result":
            return self.comparison_result
        if text.startswith("wire-send "):
            assert self.peer_socket is not None
            self.peer_socket.sendall(bytes.fromhex(text.removeprefix("wire-send ")))
            return "ok"
        match text:
            case "phone-connecting": self.connecting = True
            case "phone-accepted": self.connecting = False
            case "wire-read":
                assert self.peer_socket is not None
                try:
                    payload = self.peer_socket.recv(8192)
                    return payload.hex() if payload else "closed"
                except TimeoutError:
                    return "open"
            case "state":
                return json.dumps({"properties": self.properties, "profile": self.profile,
                    "default_agent": self.default_agent, "removed": self.removed, "helper": self.helper,
                    "disconnected": self.disconnected,
                    "cancel_unpaired": self.cancel_unpaired,
                    # Every pairing-destructive call the helper made: RemoveDevice, CancelPairing
                    # and Disconnect. The adapter is shared (#136), so this must stay 0.
                    "destructive": self.remove_attempts + self.cancel_calls + len(self.disconnected),
                    "bonded": self.present and self.paired and self.bonded,
                    "paired": self.present and self.paired,
                    "register_attempts": self.register_attempts,
                    "unregister_attempts": self.unregister_attempts,
                    "closed_while_connecting": self.closed_while_connecting,
                    "remove_attempts": self.remove_attempts, "extras": len(self.extras)})
            case "just-works":
                # A pairing that shows no number: BlueZ asks the agent to authorize it without
                # a confirmation. The bond forms only if the agent allows it.
                result = self.callback("RequestAuthorization")
                if result == "allowed":
                    self.paired = self.bonded = True
                return result
            case "multiple": self.multiple = True
            case "single": self.multiple = False
            case "observe-other": self.observed_device = OTHER
            case "observe-first": self.observed_device = DEVICE
            case "paired": self.paired = True; self.bonded = True
            case "temporary-pair": self.paired = True; self.bonded = False
            case "unpaired": self.paired = False; self.bonded = False
            case "restore": self.present = True
            case "remove": self.present = False
            case "owner-during-inventory": self.owner_during_inventory = True
            case "recreate":
                self.bus.emit_signal(None, "/", "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved",
                                     GLib.Variant("(oas)", (DEVICE, ["org.bluez.Device1"])))
            case "adapter-recreate":
                self.bus.emit_signal(None, "/", "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved",
                                     GLib.Variant("(oas)", (ADAPTER, ["org.bluez.Adapter1"])))
            case "bond-cycle":
                self.bus.emit_signal(None, DEVICE, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                     GLib.Variant("(sa{sv}as)", ("org.bluez.Device1", {"Bonded": GLib.Variant("b", False)}, [])))
            case "connected-false" | "connected-true" | "connected-invalidated":
                self.connected = text == "connected-true"
                self.bus.emit_signal(None, DEVICE, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                    GLib.Variant("(sa{sv}as)", ("org.bluez.Device1",
                        {} if text == "connected-invalidated" else {"Connected": GLib.Variant("b", text == "connected-true")},
                        ["Connected"] if text == "connected-invalidated" else [])))
            case "wire-eof":
                assert self.peer_socket is not None
                self.peer_socket.shutdown(socket.SHUT_WR)
            case "wire-shutdown-read":
                assert self.peer_socket is not None
                self.peer_socket.shutdown(socket.SHUT_RD)
            case "hide-extras": self.hide_extras = True
            case "show-extras": self.hide_extras = False
            case "slow-remove": self.remove_delay_ms = 400
            case "fast-remove": self.remove_delay_ms = 0; self.disconnect_delay_ms = 0
            case "fail-remove": self.fail_remove = True
            case "allow-remove": self.fail_remove = False
            case "fail-set": self.fail_set = True
            case "allow-set": self.fail_set = False
            case "fail-register-hfp": self.fail_register.add(HFP)
            case "allow-register-hfp": self.fail_register.discard(HFP)
            case "late-register-hfp": self.late_register.add(HFP)
            case "late-register-aa": self.late_register.add(AA)
            case "timeout-register-aa": self.timeout_register.add(AA)
            case "allow-timeout-register-aa": self.timeout_register.discard(AA)
            case "fail-unregister": self.fail_unregister = True
            case "allow-unregister": self.fail_unregister = False
            case "slow-inventory": self.slow_inventory = True
            case "fast-inventory": self.slow_inventory = False
            case "fail-inventory": self.fail_inventory = True
            case "allow-inventory": self.fail_inventory = False
            case "release-name":
                self.name("ReleaseName", GLib.Variant("(s)", ("org.bluez",)))
                self.profile.clear()
            case "acquire-name": self.name("RequestName", GLib.Variant("(su)", ("org.bluez", 0)))
            case "fd-eof":
                assert self.peer_socket is not None
                try:
                    return "closed" if self.peer_socket.recv(1) == b"" else "data"
                except TimeoutError:
                    return "open"
            case _:
                return self.callback(text)
        return "ok"
def main() -> None:
    mock = MockBluez(sys.argv[1])
    loop = GLib.MainLoop()
    worker = threading.Thread(target=loop.run, daemon=True)
    worker.start()
    print("ready", flush=True)
    for command in sys.stdin:
        print(mock.command(command.strip()), flush=True)
    loop.quit()
    worker.join(timeout=2)


if __name__ == "__main__":
    main()
