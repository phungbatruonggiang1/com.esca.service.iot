// esca-bled: BLE central for sensors and a time-limited set-up peripheral
// for the phone (SDD-23). D-Bus: vn.sparc.esca.Ble1. Everything goes
// through BlueZ (org.bluez), which shares hci0 with esca-settingsd.
//
// Calls BlueZ may answer by calling back into this process (registering
// the GATT application or the advertisement) are made asynchronously so the
// loop stays free to answer.

#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <pwd.h>
#include <set>

#include <esca/core/core.hpp>

#include "logic.hpp"

using namespace esca;
using namespace esca::ble;

namespace {

using Clock = std::chrono::steady_clock;
using Props = std::map<std::string, sdbus::Variant>;
using Managed = std::map<sdbus::ObjectPath, std::map<std::string, Props>>;

const char *kAdapter = "org.bluez.Adapter1";
const char *kDevice = "org.bluez.Device1";
const char *kChar = "org.bluez.GattCharacteristic1";

std::string userOf(uid_t uid)
{
    if (const passwd *pw = getpwuid(uid))
        return pw->pw_name;
    return std::to_string(uid);
}

struct Dev {
    std::string path, addr, name;
    int16_t rssi = 0;
    bool paired = false, connected = false, resolved = false;
    std::vector<std::string> uuids;
    Backoff backoff;
    bool connecting = false;
    std::set<std::string> subscriptions; ///< normalized UUIDs to notify after (re)connect
};

struct Char {
    std::string uuid, device;
};

template <typename T> std::optional<T> prop(const Props &p, const char *name)
{
    const auto it = p.find(name);
    if (it == p.end())
        return std::nullopt;
    try {
        return it->second.get<T>();
    } catch (const sdbus::Error &) {
        return std::nullopt;
    }
}

} // namespace

int main(int argc, char **argv)
try {
    Service svc({ "ble", "vn.sparc.esca.Ble1" }, argc, argv);
    const auto &cfg = svc.config();
    auto &bus = svc.bus();

    const sdbus::ServiceName bluez { cfg.get("ble.bluez", "org.bluez") };
    const std::string adapterPath = "/org/bluez/" + cfg.get("ble.adapter", "hci0");
    const unsigned maxConnections = static_cast<unsigned>(cfg.getInt("ble.max_connections", 7));
    const bool autoconnect = cfg.getBool("ble.autoconnect", true);
    const unsigned setupDefault = static_cast<unsigned>(cfg.getInt("setup.window_s", 300));
    const unsigned setupMax = static_cast<unsigned>(cfg.getInt("setup.max_window_s", 900));
    const std::string setupUuid = normalizeUuid(cfg.get("setup.service_uuid", "5e7c0001-8a3d-4f3e-9b8c-2d1f0e6a7b10"));
    const std::string rxUuid = normalizeUuid(cfg.get("setup.rx_uuid", "5e7c0002-8a3d-4f3e-9b8c-2d1f0e6a7b10"));
    const std::string txUuid = normalizeUuid(cfg.get("setup.tx_uuid", "5e7c0003-8a3d-4f3e-9b8c-2d1f0e6a7b10"));
    const std::string localName = cfg.get("setup.local_name", "ESCA");
    const bool guarded = cfg.getBool("ble.guard", true);

    auto object = sdbus::createObject(bus, svc.objectPath());
    const auto iface = svc.interfaceName();
    GuardClient guard(bus);
    auto notifier = sdbus::createProxy(bus, sdbus::ServiceName { "vn.sparc.esca.Notification1" },
                                       sdbus::ObjectPath { "/vn/sparc/esca/Notification1" });

    std::map<std::string, Dev> devs;    // by object path
    std::map<std::string, Char> chars;  // by object path
    std::map<std::string, std::unique_ptr<sdbus::IProxy>> proxies;
    bool adapterPresent = false;
    bool scanning = false;
    std::vector<std::string> scanFilter;

    auto proxyFor = [&](const std::string &path) -> sdbus::IProxy & {
        auto &p = proxies[path];
        if (!p)
            p = sdbus::createProxy(bus, bluez, sdbus::ObjectPath { path });
        return *p;
    };
    auto devByAddr = [&](const std::string &addr) -> Dev & {
        std::string path;
        try {
            path = devicePath(adapterPath, addr);
        } catch (const std::invalid_argument &e) {
            error::raise(error::InvalidArgument, e.what());
        }
        const auto it = devs.find(path);
        if (it == devs.end())
            error::raise(error::NotFound, "unknown device " + addr + " (scan first)");
        return it->second;
    };
    auto charFor = [&](const Dev &d, const std::string &uuid) -> std::string {
        for (const auto &[path, c] : chars)
            if (c.device == d.path && c.uuid == uuid)
                return path;
        return {};
    };
    auto connectedCount = [&] {
        unsigned n = 0;
        for (const auto &[p, d] : devs)
            n += d.connected;
        return n;
    };
    auto updateState = [&] {
        if (!adapterPresent)
            svc.setState(ServiceState::Degraded, "no Bluetooth adapter " + adapterPath);
        else
            svc.setState(ServiceState::Ok);
    };

    std::function<void(Dev &)> startNotifications = [&](Dev &d) {
        for (const auto &uuid : d.subscriptions) {
            const std::string path = charFor(d, uuid);
            if (path.empty())
                continue;
            proxyFor(path).callMethodAsync("StartNotify").onInterface(kChar).uponReplyInvoke(
                [addr = d.addr, uuid](std::optional<sdbus::Error> e) {
                    if (e)
                        ESCA_WARN("notify %s %s: %s", addr.c_str(), uuid.c_str(), e->getMessage().c_str());
                });
        }
    };

    auto applyDevice = [&](const std::string &path, const Props &p, bool added) {
        auto &d = devs[path];
        const bool fresh = d.path.empty();
        d.path = path;
        if (auto a = prop<std::string>(p, "Address"))
            d.addr = *a;
        else if (d.addr.empty())
            d.addr = addrFromPath(path).value_or("");
        if (auto n = prop<std::string>(p, "Alias"))
            d.name = *n;
        if (auto n = prop<std::string>(p, "Name"))
            d.name = *n;
        if (auto r = prop<int16_t>(p, "RSSI"))
            d.rssi = *r;
        if (auto u = prop<std::vector<std::string>>(p, "UUIDs"))
            d.uuids = *u;
        if (auto b = prop<bool>(p, "Paired"))
            d.paired = *b;
        if (auto b = prop<bool>(p, "ServicesResolved")) {
            const bool was = d.resolved;
            d.resolved = *b;
            if (d.resolved && !was)
                startNotifications(d);
        }
        if (auto c = prop<bool>(p, "Connected"); c && *c != d.connected) {
            d.connected = *c;
            if (d.connected)
                d.backoff.succeeded();
            else
                d.backoff.failed(Clock::now()); // first retry after 1 s, then doubling
            object->emitSignal("ConnectionChanged").onInterface(iface).withArguments(d.addr, d.connected);
            ESCA_EVENT(log::Level::Info, d.connected ? "connected" : "disconnected", "%s %s", d.addr.c_str(), d.name.c_str());
        }
        if (scanning && (fresh || added || p.count("RSSI")) && matchesFilter(d.uuids, scanFilter))
            object->emitSignal("DeviceFound").onInterface(iface).withArguments(d.addr, d.name, d.rssi);
    };

    auto applyInterfaces = [&](const std::string &path, const std::map<std::string, Props> &ifs, bool added) {
        if (path == adapterPath && ifs.count(kAdapter)) {
            adapterPresent = true;
            updateState();
        }
        if (const auto it = ifs.find(kDevice); it != ifs.end() && path.rfind(adapterPath + "/", 0) == 0)
            applyDevice(path, it->second, added);
        if (const auto it = ifs.find(kChar); it != ifs.end()) {
            Char c;
            try {
                c.uuid = normalizeUuid(prop<std::string>(it->second, "UUID").value_or(""));
            } catch (const std::invalid_argument &) {
                return;
            }
            c.device = deviceOfPath(path);
            chars[path] = c;
            // A characteristic appearing on a connected device that wants it.
            if (const auto d = devs.find(c.device); d != devs.end() && d->second.resolved && d->second.subscriptions.count(c.uuid))
                startNotifications(d->second);
        }
    };

    // --- follow BlueZ's objects ---------------------------------------------------
    auto root = sdbus::createProxy(bus, bluez, sdbus::ObjectPath { "/" });
    root->uponSignal("InterfacesAdded").onInterface("org.freedesktop.DBus.ObjectManager")
        .call([&](const sdbus::ObjectPath &path, const std::map<std::string, Props> &ifs) { applyInterfaces(path, ifs, true); });
    root->uponSignal("InterfacesRemoved").onInterface("org.freedesktop.DBus.ObjectManager")
        .call([&](const sdbus::ObjectPath &path, const std::vector<std::string> &ifs) {
            for (const auto &i : ifs) {
                if (i == kDevice) {
                    devs.erase(path);
                    proxies.erase(path);
                } else if (i == kChar) {
                    chars.erase(path);
                    proxies.erase(path);
                } else if (i == kAdapter && path == adapterPath) {
                    adapterPresent = false;
                    updateState();
                }
            }
        });
    bus.addMatch("type='signal',sender='" + std::string(bluez) +
                     "',interface='org.freedesktop.DBus.Properties',member='PropertiesChanged'",
                 [&](sdbus::Message msg) {
                     std::string ifaceName;
                     Props changed;
                     msg >> ifaceName >> changed;
                     const std::string path = msg.getPath();
                     if (ifaceName == kDevice && devs.count(path)) {
                         applyDevice(path, changed, false);
                     } else if (ifaceName == kChar) {
                         const auto c = chars.find(path);
                         const auto v = prop<std::vector<uint8_t>>(changed, "Value");
                         if (c != chars.end() && v)
                             if (const auto d = devs.find(c->second.device); d != devs.end())
                                 object->emitSignal("Notification").onInterface(iface).withArguments(d->second.addr, c->second.uuid, *v);
                     } else if (ifaceName == kAdapter && path == adapterPath) {
                         if (auto b = prop<bool>(changed, "Discovering"))
                             scanning = *b && scanning;
                     }
                 });
    auto loadAll = [&] {
        try {
            Managed objs;
            root->callMethod("GetManagedObjects").onInterface("org.freedesktop.DBus.ObjectManager")
                .withTimeout(std::chrono::seconds(5)).storeResultsTo(objs);
            for (const auto &[path, ifs] : objs)
                applyInterfaces(path, ifs, false);
        } catch (const sdbus::Error &e) {
            ESCA_WARN("BlueZ not available: %s", e.getMessage().c_str());
        }
        updateState();
    };

    // --- the agent: passkeys go to the screen -----------------------------------
    const sdbus::ObjectPath agentPath { std::string(svc.objectPath()) + "/agent" };
    bool setupOpen = false;
    auto agent = sdbus::createObject(bus, agentPath);
    auto reject = [](const std::string &why) {
        throw sdbus::Error(sdbus::Error::Name { "org.bluez.Error.Rejected" }, why);
    };
    std::set<std::string> pairing; // device paths we asked to pair
    agent->addVTable(
        sdbus::registerMethod("Release").implementedAs([] {}),
        sdbus::registerMethod("RequestPinCode").implementedAs([&](const sdbus::ObjectPath &) -> std::string {
            reject("PIN codes are not supported");
            return {};
        }),
        sdbus::registerMethod("DisplayPinCode").implementedAs([&](const sdbus::ObjectPath &, const std::string &) {}),
        sdbus::registerMethod("RequestPasskey").implementedAs([&](const sdbus::ObjectPath &) -> uint32_t {
            reject("this board cannot type a passkey");
            return 0;
        }),
        sdbus::registerMethod("DisplayPasskey").implementedAs([&](const sdbus::ObjectPath &dev, uint32_t passkey, uint16_t entered) {
            if (entered > 0)
                return;
            const std::string addr = addrFromPath(dev).value_or("?");
            ESCA_EVENT(log::Level::Info, "passkey", "pairing with %s", addr.c_str());
            try {
                notifier->callMethod("Notify").onInterface("vn.sparc.esca.Notification1")
                    .withArguments(std::string("ble"), std::string("info"), std::string("alert"), std::string("Bluetooth pairing"),
                                   "Enter " + passkeyText(passkey) + " on the device " + addr, std::vector<std::string> {},
                                   uint32_t(60000), Props { { "key", sdbus::Variant(std::string("passkey")) } })
                    .dontExpectReply();
            } catch (const sdbus::Error &) {
            }
        }),
        sdbus::registerMethod("RequestConfirmation").implementedAs([&](const sdbus::ObjectPath &, uint32_t) {
            reject("no one can confirm on this board");
        }),
        sdbus::registerMethod("RequestAuthorization").implementedAs([&](const sdbus::ObjectPath &dev) {
            if (!setupOpen && !pairing.count(dev))
                reject("pairing is closed");
        }),
        sdbus::registerMethod("AuthorizeService").implementedAs([&](const sdbus::ObjectPath &dev, const std::string &) {
            const auto d = devs.find(dev);
            if (!setupOpen && !pairing.count(dev) && !(d != devs.end() && d->second.paired))
                reject("not authorized");
        }),
        sdbus::registerMethod("Cancel").implementedAs([] {}))
        .forInterface("org.bluez.Agent1");
    auto registerAgent = [&] {
        proxyFor("/org/bluez").callMethodAsync("RegisterAgent").onInterface("org.bluez.AgentManager1")
            .withArguments(agentPath, std::string("DisplayOnly"))
            .uponReplyInvoke([&](std::optional<sdbus::Error> e) {
                if (e && e->getName() != "org.bluez.Error.AlreadyExists") {
                    ESCA_WARN("agent not registered: %s", e->getMessage().c_str());
                    return;
                }
                proxyFor("/org/bluez").callMethodAsync("RequestDefaultAgent").onInterface("org.bluez.AgentManager1")
                    .withArguments(agentPath).uponReplyInvoke([](std::optional<sdbus::Error>) {});
            });
    };

    // --- the set-up peripheral ------------------------------------------------------
    const std::string appPath = std::string(svc.objectPath()) + "/setup";
    const sdbus::ObjectPath advPath { std::string(svc.objectPath()) + "/adv" };
    std::unique_ptr<sdbus::IObject> gattService, rxChar, txChar, adv;
    std::optional<sdbus::Slot> appManager;
    std::vector<uint8_t> txValue;
    bool txNotifying = false;
    std::size_t mtu = 20;
    LineAssembler lines;
    Clock::time_point setupUntil {};

    auto closeSetup = [&](const char *why) {
        if (!setupOpen)
            return;
        setupOpen = false;
        auto &ad = proxyFor(adapterPath);
        ad.callMethodAsync("UnregisterAdvertisement").onInterface("org.bluez.LEAdvertisingManager1").withArguments(advPath)
            .uponReplyInvoke([](std::optional<sdbus::Error>) {});
        ad.callMethodAsync("UnregisterApplication").onInterface("org.bluez.GattManager1")
            .withArguments(sdbus::ObjectPath { appPath })
            .uponReplyInvoke([](std::optional<sdbus::Error>) {});
        try {
            ad.setProperty("Pairable").onInterface(kAdapter).toValue(false);
        } catch (const sdbus::Error &) {
        }
        rxChar.reset();
        txChar.reset();
        gattService.reset();
        adv.reset();
        appManager.reset();
        lines.reset();
        txNotifying = false;
        ESCA_EVENT(log::Level::Info, "setup-closed", "set-up window closed (%s)", why);
    };

    auto openSetup = [&](unsigned seconds) {
        if (!adapterPresent)
            error::raise(error::Unavailable, "no Bluetooth adapter");
        setupUntil = Clock::now() + std::chrono::seconds(seconds);
        if (setupOpen)
            return; // extends the window
        const sdbus::ObjectPath svcPath { appPath + "/service0" };
        appManager = bus.addObjectManager(sdbus::ObjectPath { appPath }, sdbus::return_slot);
        gattService = sdbus::createObject(bus, svcPath);
        gattService->addVTable(
            sdbus::registerProperty("UUID").withGetter([&] { return setupUuid; }),
            sdbus::registerProperty("Primary").withGetter([] { return true; }))
            .forInterface("org.bluez.GattService1");
        rxChar = sdbus::createObject(bus, sdbus::ObjectPath { appPath + "/service0/char0" });
        rxChar->addVTable(
            sdbus::registerProperty("UUID").withGetter([&] { return rxUuid; }),
            sdbus::registerProperty("Service").withGetter([svcPath] { return svcPath; }),
            // Writes only on an encrypted, authenticated (passkey) link (QA01).
            sdbus::registerProperty("Flags").withGetter([] { return std::vector<std::string> { "encrypt-authenticated-write" }; }),
            sdbus::registerMethod("WriteValue").implementedAs([&](const std::vector<uint8_t> &value, const Props &opts) {
                if (auto m = prop<uint16_t>(opts, "mtu"); m && *m > 3)
                    mtu = *m - 3;
                for (const auto &line : lines.feed(value))
                    object->emitSignal("SetupData").onInterface(iface).withArguments(std::vector<uint8_t>(line.begin(), line.end()));
            }))
            .forInterface(kChar);
        txChar = sdbus::createObject(bus, sdbus::ObjectPath { appPath + "/service0/char1" });
        txChar->addVTable(
            sdbus::registerProperty("UUID").withGetter([&] { return txUuid; }),
            sdbus::registerProperty("Service").withGetter([svcPath] { return svcPath; }),
            sdbus::registerProperty("Flags").withGetter([] { return std::vector<std::string> { "notify", "encrypt-authenticated-read" }; }),
            sdbus::registerProperty("Value").withGetter([&] { return txValue; }),
            sdbus::registerProperty("Notifying").withGetter([&] { return txNotifying; }),
            sdbus::registerMethod("ReadValue").implementedAs([&](const Props &) { return txValue; }),
            sdbus::registerMethod("StartNotify").implementedAs([&] { txNotifying = true; }),
            sdbus::registerMethod("StopNotify").implementedAs([&] { txNotifying = false; }))
            .forInterface(kChar);
        adv = sdbus::createObject(bus, advPath);
        adv->addVTable(
            sdbus::registerProperty("Type").withGetter([] { return std::string("peripheral"); }),
            sdbus::registerProperty("ServiceUUIDs").withGetter([&] { return std::vector<std::string> { setupUuid }; }),
            sdbus::registerProperty("LocalName").withGetter([&] { return localName; }),
            sdbus::registerMethod("Release").implementedAs([] {}))
            .forInterface("org.bluez.LEAdvertisement1");
        setupOpen = true;
        auto &ad = proxyFor(adapterPath);
        try {
            ad.setProperty("Pairable").onInterface(kAdapter).toValue(true);
        } catch (const sdbus::Error &) {
        }
        ad.callMethodAsync("RegisterApplication").onInterface("org.bluez.GattManager1")
            .withArguments(sdbus::ObjectPath { appPath }, Props {})
            .uponReplyInvoke([&](std::optional<sdbus::Error> e) {
                if (e) {
                    ESCA_ERROR("set-up service not registered: %s", e->getMessage().c_str());
                    closeSetup("GATT registration failed");
                }
            });
        ad.callMethodAsync("RegisterAdvertisement").onInterface("org.bluez.LEAdvertisingManager1")
            .withArguments(advPath, Props {})
            .uponReplyInvoke([&](std::optional<sdbus::Error> e) {
                if (e) {
                    ESCA_ERROR("advertisement not registered: %s", e->getMessage().c_str());
                    closeSetup("advertising failed");
                }
            });
        ESCA_EVENT(log::Level::Info, "setup-open", "set-up window open for %u s", seconds);
    };

    // --- Ble1 ------------------------------------------------------------------------
    auto caller = [&] { return userOf(object->getCurrentlyProcessedMessage().getCredsUid()); };
    object->addVTable(
        sdbus::registerMethod("Scan").implementedAs([&](bool on, const std::vector<std::string> &uuids) {
            if (!adapterPresent)
                error::raise(error::Unavailable, "no Bluetooth adapter");
            auto &ad = proxyFor(adapterPath);
            try {
                if (on) {
                    std::vector<std::string> f;
                    for (const auto &u : uuids)
                        f.push_back(normalizeUuid(u));
                    scanFilter = f;
                    ad.callMethod("SetDiscoveryFilter").onInterface(kAdapter).withTimeout(std::chrono::seconds(5))
                        .withArguments(Props { { "Transport", sdbus::Variant(std::string("le")) }, { "UUIDs", sdbus::Variant(f) } });
                    if (!scanning)
                        ad.callMethod("StartDiscovery").onInterface(kAdapter).withTimeout(std::chrono::seconds(5));
                    scanning = true;
                    // Devices already known are reported at once.
                    for (const auto &[p, d] : devs)
                        if (matchesFilter(d.uuids, scanFilter))
                            object->emitSignal("DeviceFound").onInterface(iface).withArguments(d.addr, d.name, d.rssi);
                } else if (scanning) {
                    scanning = false;
                    ad.callMethod("StopDiscovery").onInterface(kAdapter).withTimeout(std::chrono::seconds(5));
                }
            } catch (const std::invalid_argument &e) {
                error::raise(error::InvalidArgument, e.what());
            } catch (const sdbus::Error &e) {
                error::raise(error::Unavailable, e.getMessage());
            }
        }),
        sdbus::registerMethod("ListDevices").implementedAs([&] {
            std::vector<sdbus::Struct<std::string, std::string, int16_t, bool>> out;
            for (const auto &[p, d] : devs)
                out.emplace_back(d.addr, d.name, d.rssi, d.paired);
            return out;
        }),
        sdbus::registerMethod("Pair").implementedAs([&](sdbus::Result<> &&result, const std::string &addr) {
            Dev &d = devByAddr(addr);
            if (connectedCount() >= maxConnections && !d.connected)
                error::raise(error::Busy, "already " + std::to_string(maxConnections) + " connections");
            auto r = std::make_shared<sdbus::Result<>>(std::move(result));
            const std::string path = d.path;
            pairing.insert(path);
            ESCA_EVENT(log::Level::Info, "pair", "%s by %s", addr.c_str(), caller().c_str());
            auto finish = [&, r, path](std::optional<sdbus::Error> e) {
                pairing.erase(path);
                if (e && e->getName() != "org.bluez.Error.AlreadyExists") {
                    r->returnError(sdbus::Error(sdbus::Error::Name { error::Unavailable }, e->getMessage()));
                    return;
                }
                try {
                    proxyFor(path).setProperty("Trusted").onInterface(kDevice).toValue(true);
                } catch (const sdbus::Error &) {
                }
                proxyFor(path).callMethodAsync("Connect").onInterface(kDevice).withTimeout(std::chrono::seconds(30))
                    .uponReplyInvoke([r](std::optional<sdbus::Error> ce) {
                        if (ce)
                            r->returnError(sdbus::Error(sdbus::Error::Name { error::Unavailable }, ce->getMessage()));
                        else
                            r->returnResults();
                    });
            };
            if (d.paired)
                finish(std::nullopt);
            else
                proxyFor(path).callMethodAsync("Pair").onInterface(kDevice).withTimeout(std::chrono::seconds(60)).uponReplyInvoke(finish);
        }),
        sdbus::registerMethod("Forget").implementedAs([&](const std::string &addr) {
            Dev &d = devByAddr(addr);
            try {
                proxyFor(adapterPath).callMethod("RemoveDevice").onInterface(kAdapter).withArguments(sdbus::ObjectPath { d.path });
            } catch (const sdbus::Error &e) {
                error::raise(error::Unavailable, e.getMessage());
            }
            ESCA_EVENT(log::Level::Info, "forget", "%s by %s", addr.c_str(), caller().c_str());
        }),
        sdbus::registerMethod("ReadChar").implementedAs([&](sdbus::Result<std::vector<uint8_t>> &&result, const std::string &addr,
                                                             const std::string &uuidIn) {
            Dev &d = devByAddr(addr);
            std::string uuid;
            try {
                uuid = normalizeUuid(uuidIn);
            } catch (const std::invalid_argument &e) {
                error::raise(error::InvalidArgument, e.what());
            }
            if (!d.connected || !d.resolved)
                error::raise(error::Unavailable, addr + " is not connected");
            const std::string path = charFor(d, uuid);
            if (path.empty())
                error::raise(error::NotFound, addr + " has no characteristic " + uuid);
            auto r = std::make_shared<sdbus::Result<std::vector<uint8_t>>>(std::move(result));
            proxyFor(path).callMethodAsync("ReadValue").onInterface(kChar).withTimeout(std::chrono::seconds(5))
                .withArguments(Props {})
                .uponReplyInvoke([r](std::optional<sdbus::Error> e, std::vector<uint8_t> v) {
                    if (e)
                        r->returnError(sdbus::Error(sdbus::Error::Name { error::Unavailable }, e->getMessage()));
                    else
                        r->returnResults(v);
                });
        }),
        sdbus::registerMethod("WriteChar").implementedAs([&](sdbus::Result<> &&result, const std::string &addr,
                                                              const std::string &uuidIn, const std::vector<uint8_t> &value) {
            Dev &d = devByAddr(addr);
            std::string uuid;
            try {
                uuid = normalizeUuid(uuidIn);
            } catch (const std::invalid_argument &e) {
                error::raise(error::InvalidArgument, e.what());
            }
            if (!d.connected || !d.resolved)
                error::raise(error::Unavailable, addr + " is not connected");
            const std::string path = charFor(d, uuid);
            if (path.empty())
                error::raise(error::NotFound, addr + " has no characteristic " + uuid);
            // A write to a device is an action like any other (TC03, QA03).
            if (guarded) {
                const Decision dec = guard.check(caller(), "ble.write", addr, { { "uuid", sdbus::Variant(uuid) } });
                if (!dec.allowed())
                    error::raise(error::Denied, dec.reason.empty() ? "refused by the guard" : dec.reason);
            }
            auto r = std::make_shared<sdbus::Result<>>(std::move(result));
            proxyFor(path).callMethodAsync("WriteValue").onInterface(kChar).withTimeout(std::chrono::seconds(5))
                .withArguments(value, Props { { "type", sdbus::Variant(std::string("request")) } })
                .uponReplyInvoke([r](std::optional<sdbus::Error> e) {
                    if (e)
                        r->returnError(sdbus::Error(sdbus::Error::Name { error::Unavailable }, e->getMessage()));
                    else
                        r->returnResults();
                });
        }),
        sdbus::registerMethod("Subscribe").implementedAs([&](const std::string &addr, const std::string &uuidIn) {
            Dev &d = devByAddr(addr);
            try {
                d.subscriptions.insert(normalizeUuid(uuidIn));
            } catch (const std::invalid_argument &e) {
                error::raise(error::InvalidArgument, e.what());
            }
            // Started now if connected, otherwise on every (re)connection.
            if (d.connected && d.resolved)
                startNotifications(d);
        }),
        sdbus::registerMethod("OpenSetup").implementedAs([&](uint32_t seconds) {
            const unsigned s = seconds == 0 ? setupDefault : std::min<unsigned>(seconds, setupMax);
            ESCA_EVENT(log::Level::Info, "setup", "opened for %u s by %s", s, caller().c_str());
            openSetup(s);
        }),
        sdbus::registerMethod("CloseSetup").implementedAs([&] { closeSetup("closed by request"); }),
        sdbus::registerMethod("SetupReply").implementedAs([&](const std::vector<uint8_t> &line) {
            if (!setupOpen)
                error::raise(error::Unavailable, "the set-up window is closed");
            if (!txNotifying)
                error::raise(error::Unavailable, "the phone is not listening");
            for (const auto &chunk : chunkLine(std::string(line.begin(), line.end()), mtu)) {
                txValue = chunk;
                txChar->emitPropertiesChangedSignal(sdbus::InterfaceName { kChar }, { sdbus::PropertyName { "Value" } });
            }
        }),
        sdbus::registerProperty("SetupOpen").withGetter([&] { return setupOpen; }),
        sdbus::registerSignal("DeviceFound").withParameters<std::string, std::string, int16_t>(),
        sdbus::registerSignal("Notification").withParameters<std::string, std::string, std::vector<uint8_t>>(),
        sdbus::registerSignal("ConnectionChanged").withParameters<std::string, bool>(),
        sdbus::registerSignal("SetupData").withParameters<std::vector<uint8_t>>())
        .forInterface(iface);

    // --- BlueZ (re)start ---------------------------------------------------------------
    auto busDaemon = sdbus::createProxy(bus, sdbus::ServiceName { "org.freedesktop.DBus" }, sdbus::ObjectPath { "/org/freedesktop/DBus" });
    busDaemon->uponSignal("NameOwnerChanged").onInterface("org.freedesktop.DBus")
        .call([&](const std::string &name, const std::string &, const std::string &owner) {
            if (name != std::string(bluez))
                return;
            devs.clear();
            chars.clear();
            proxies.clear();
            adapterPresent = false;
            scanning = false;
            if (!owner.empty()) {
                loadAll();
                registerAgent();
            } else {
                updateState();
            }
        });

    // --- reconnect bonded devices, close the window --------------------------------
    svc.every(std::chrono::seconds(1), [&] {
        const auto now = Clock::now();
        if (setupOpen && now >= setupUntil)
            closeSetup("window elapsed");
        if (!autoconnect || !adapterPresent)
            return;
        for (auto &[path, d] : devs) {
            if (!d.paired || d.connected || d.connecting || !d.backoff.due(now))
                continue;
            if (connectedCount() >= maxConnections) {
                ESCA_WARN("not reconnecting %s: %u connections already", d.addr.c_str(), maxConnections);
                d.backoff.failed(now);
                continue;
            }
            d.connecting = true;
            proxyFor(path).callMethodAsync("Connect").onInterface(kDevice).withTimeout(std::chrono::seconds(30))
                .uponReplyInvoke([&, path = path](std::optional<sdbus::Error> e) {
                    const auto it = devs.find(path);
                    if (it == devs.end())
                        return;
                    it->second.connecting = false;
                    if (e)
                        it->second.backoff.failed(Clock::now());
                });
        }
    });

    svc.after(std::chrono::milliseconds(0), [&] {
        loadAll();
        registerAgent();
    });
    const int r = svc.run();
    closeSetup("stopping");
    return r;
} catch (const std::exception &e) {
    std::fprintf(stderr, "esca-bled: fatal: %s\n", e.what());
    return 1;
}
