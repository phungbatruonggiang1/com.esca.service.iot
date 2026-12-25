#!/usr/bin/env python3
"""Just enough of BlueZ on the session bus for test/integration-ble.sh.

Adapter hci0 finds two devices when discovery starts: a thermometer
(AA:BB:CC:DD:EE:01, Environmental Sensing 181a) and a battery-only device
(AA:BB:CC:DD:EE:02, 180f). Pairing the thermometer asks the agent to
display a passkey; connecting it resolves a temperature characteristic
(2a6e, read and notify) and a writable one (2a39). Registering a GATT
application makes a pretend phone write a JSON line to its rx
characteristic and listen on tx. Events are printed for the test to grep.
"""
import sys

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus = dbus.SessionBus()
name = dbus.service.BusName("org.bluez", bus)

OM = "org.freedesktop.DBus.ObjectManager"
PROPS = "org.freedesktop.DBus.Properties"
objects = {}  # path -> Obj


def log(*a):
    print(*a, flush=True)


class Root(dbus.service.Object):
    def __init__(self):
        super().__init__(bus, "/")

    @dbus.service.method(OM, out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        return {p: o.ifaces for p, o in objects.items()}

    @dbus.service.signal(OM, signature="oa{sa{sv}}")
    def InterfacesAdded(self, path, ifaces):
        pass

    @dbus.service.signal(OM, signature="oas")
    def InterfacesRemoved(self, path, ifaces):
        pass


root = Root()


class Obj(dbus.service.Object):
    def __init__(self, path, ifaces):
        super().__init__(bus, path)
        self.path = path
        self.ifaces = ifaces
        objects[path] = self
        root.InterfacesAdded(path, ifaces)

    def remove(self):
        del objects[self.path]
        root.InterfacesRemoved(self.path, list(self.ifaces.keys()))
        self.remove_from_connection()

    def set(self, iface, key, value):
        self.ifaces[iface][key] = value
        self.PropertiesChanged(iface, {key: value}, [])

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, iface, key):
        return self.ifaces[iface][key]

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        return self.ifaces[iface]

    @dbus.service.method(PROPS, in_signature="ssv")
    def Set(self, iface, key, value):
        log("set", self.path, key, bool(value) if isinstance(value, dbus.Boolean) else value)
        self.set(iface, key, value)

    @dbus.service.signal(PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, iface, changed, invalidated):
        pass


agent = {}
DEV1 = "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_01"
DEV2 = "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_02"


class AgentManager(Obj):
    def __init__(self):
        super().__init__("/org/bluez", {"org.bluez.AgentManager1": {}})

    @dbus.service.method("org.bluez.AgentManager1", in_signature="os", sender_keyword="sender")
    def RegisterAgent(self, path, capability, sender=None):
        agent["path"], agent["sender"] = path, sender
        log("agent", path, capability)

    @dbus.service.method("org.bluez.AgentManager1", in_signature="o")
    def RequestDefaultAgent(self, path):
        log("default-agent", path)


class Char(Obj):
    def __init__(self, path, uuid, flags, value):
        super().__init__(path, {"org.bluez.GattCharacteristic1": {
            "UUID": uuid, "Flags": dbus.Array(flags, signature="s"),
            "Value": dbus.Array(value, signature="y")}})
        self.notifying = False

    @dbus.service.method("org.bluez.GattCharacteristic1", in_signature="a{sv}", out_signature="ay")
    def ReadValue(self, opts):
        log("read", self.ifaces["org.bluez.GattCharacteristic1"]["UUID"])
        return self.ifaces["org.bluez.GattCharacteristic1"]["Value"]

    @dbus.service.method("org.bluez.GattCharacteristic1", in_signature="aya{sv}")
    def WriteValue(self, value, opts):
        log("write", self.ifaces["org.bluez.GattCharacteristic1"]["UUID"], bytes(value).hex())
        self.ifaces["org.bluez.GattCharacteristic1"]["Value"] = value

    @dbus.service.method("org.bluez.GattCharacteristic1")
    def StartNotify(self):
        log("notify", self.ifaces["org.bluez.GattCharacteristic1"]["UUID"])
        self.notifying = True
        # 23.79 °C, then 24.00 °C
        GLib.timeout_add(150, lambda: self.set("org.bluez.GattCharacteristic1", "Value", dbus.Array([0x4B, 0x09], signature="y")) and False)
        GLib.timeout_add(300, lambda: self.set("org.bluez.GattCharacteristic1", "Value", dbus.Array([0x60, 0x09], signature="y")) and False)


class Device(Obj):
    def __init__(self, path, addr, name, uuids, rssi):
        super().__init__(path, {"org.bluez.Device1": {
            "Address": addr, "Name": name, "Alias": name, "RSSI": dbus.Int16(rssi),
            "UUIDs": dbus.Array(uuids, signature="s"), "Paired": False, "Trusted": False,
            "Connected": False, "ServicesResolved": False}})
        self.chars = []

    @dbus.service.method("org.bluez.Device1")
    def Pair(self):
        if agent:
            a = bus.get_object(agent["sender"], agent["path"])
            a.DisplayPasskey(dbus.ObjectPath(self.path), dbus.UInt32(42), dbus.UInt16(0),
                             dbus_interface="org.bluez.Agent1")
        self.set("org.bluez.Device1", "Paired", True)
        log("paired", self.path)

    @dbus.service.method("org.bluez.Device1")
    def Connect(self):
        if self.ifaces["org.bluez.Device1"]["Connected"]:
            return
        self.set("org.bluez.Device1", "Connected", True)
        log("connected", self.path)
        if self.path == DEV1 and not self.chars:
            Obj(self.path + "/service000a", {"org.bluez.GattService1": {
                "UUID": "0000181a-0000-1000-8000-00805f9b34fb", "Primary": True}})
            self.chars.append(Char(self.path + "/service000a/char000b",
                                   "00002a6e-0000-1000-8000-00805f9b34fb", ["read", "notify"], [0x2A, 0x09]))
            self.chars.append(Char(self.path + "/service000a/char000d",
                                   "00002a39-0000-1000-8000-00805f9b34fb", ["write"], [0]))
        self.set("org.bluez.Device1", "ServicesResolved", True)

    @dbus.service.method("org.bluez.Device1")
    def Disconnect(self):
        self.set("org.bluez.Device1", "ServicesResolved", False)
        self.set("org.bluez.Device1", "Connected", False)
        log("disconnected", self.path)


class Adapter(Obj):
    def __init__(self):
        super().__init__("/org/bluez/hci0", {
            "org.bluez.Adapter1": {"Address": "00:11:22:33:44:55", "Powered": True,
                                   "Discovering": False, "Pairable": False},
            "org.bluez.GattManager1": {}, "org.bluez.LEAdvertisingManager1": {}})
        self.devices = {}

    @dbus.service.method("org.bluez.Adapter1", in_signature="a{sv}")
    def SetDiscoveryFilter(self, f):
        log("filter", ",".join(str(u) for u in f.get("UUIDs", [])), f.get("Transport"))

    @dbus.service.method("org.bluez.Adapter1")
    def StartDiscovery(self):
        self.set("org.bluez.Adapter1", "Discovering", True)
        log("discovery on")

        def found():
            if DEV1 not in self.devices:
                self.devices[DEV1] = Device(DEV1, "AA:BB:CC:DD:EE:01", "Thermo",
                                            ["0000181a-0000-1000-8000-00805f9b34fb"], -60)
            if DEV2 not in self.devices:
                self.devices[DEV2] = Device(DEV2, "AA:BB:CC:DD:EE:02", "Tag",
                                            ["0000180f-0000-1000-8000-00805f9b34fb"], -80)
            return False
        GLib.timeout_add(100, found)

    @dbus.service.method("org.bluez.Adapter1")
    def StopDiscovery(self):
        self.set("org.bluez.Adapter1", "Discovering", False)
        log("discovery off")

    @dbus.service.method("org.bluez.Adapter1", in_signature="o")
    def RemoveDevice(self, path):
        d = self.devices.pop(str(path), None)
        if d:
            for c in d.chars:
                c.remove()
            d.remove()
        log("removed", path)

    @dbus.service.method("org.bluez.GattManager1", in_signature="oa{sv}", sender_keyword="sender")
    def RegisterApplication(self, app, opts, sender=None):
        log("app", app)

        def phone():
            om = dbus.Interface(bus.get_object(sender, app), OM)
            objs = om.GetManagedObjects()
            rx = tx = None
            for p, ifs in objs.items():
                if "org.bluez.GattService1" in ifs:
                    log("service", ifs["org.bluez.GattService1"]["UUID"])
                c = ifs.get("org.bluez.GattCharacteristic1")
                if c and "encrypt-authenticated-write" in c["Flags"]:
                    rx = p
                if c and "notify" in c["Flags"]:
                    tx = p
            log("chars", "rx" if rx else "-", "tx" if tx else "-")
            txo = bus.get_object(sender, tx)
            bus.add_signal_receiver(lambda i, ch, inv, path=None: log("tx", bytes(ch["Value"]).decode().strip()) if "Value" in ch else None,
                                    signal_name="PropertiesChanged", dbus_interface=PROPS, path=tx, path_keyword="path")
            dbus.Interface(txo, "org.bluez.GattCharacteristic1").StartNotify()
            rxi = dbus.Interface(bus.get_object(sender, rx), "org.bluez.GattCharacteristic1")
            rxi.WriteValue(dbus.Array(b'{"op": "wif', signature="y"), {"mtu": dbus.UInt16(23)})
            rxi.WriteValue(dbus.Array(b'i", "ssid": "x"}\n', signature="y"), {})
            log("phone wrote")
            return False
        GLib.timeout_add(100, phone)

    @dbus.service.method("org.bluez.GattManager1", in_signature="o")
    def UnregisterApplication(self, app):
        log("app gone", app)

    @dbus.service.method("org.bluez.LEAdvertisingManager1", in_signature="oa{sv}", sender_keyword="sender")
    def RegisterAdvertisement(self, adv, opts, sender=None):
        props = dbus.Interface(bus.get_object(sender, adv), PROPS)
        log("advertising", props.Get("org.bluez.LEAdvertisement1", "LocalName"),
            ",".join(props.Get("org.bluez.LEAdvertisement1", "ServiceUUIDs")))

    @dbus.service.method("org.bluez.LEAdvertisingManager1", in_signature="o")
    def UnregisterAdvertisement(self, adv):
        log("advertising off")


AgentManager()
Adapter()
log("ready")
GLib.MainLoop().run()
