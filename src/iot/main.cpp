// esca-iotd: things from profiles, polling, commands through the guard,
// local rules and the cloud uplink (SDD-22). D-Bus: vn.sparc.esca.Iot1.
//
// The loop thread owns the model, the rules and the D-Bus object. Transport
// calls (esca-busd, esca-bled) run on a worker thread with its own D-Bus
// connection, so a slow Modbus device never blocks the service; results come
// back to the loop through an eventfd queue.

#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <pwd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include <esca/core/core.hpp>

#include "adapters.hpp"
#include "mqtt.hpp"
#include "profile.hpp"
#include "rules.hpp"
#include "scheduler.hpp"

using namespace esca;
using namespace esca::iot;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

using Clock = std::chrono::steady_clock;

uint64_t wallMs()
{
    timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return uint64_t(t.tv_sec) * 1000ull + uint64_t(t.tv_nsec) / 1'000'000ull;
}

std::string userOf(uid_t uid)
{
    if (const passwd *pw = getpwuid(uid))
        return pw->pw_name;
    return std::to_string(uid);
}

/// Closures from any thread, run on the loop thread.
class LoopQueue {
public:
    LoopQueue() : fd_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
    ~LoopQueue() { ::close(fd_); }
    int fd() const { return fd_; }
    void post(std::function<void()> fn)
    {
        {
            std::lock_guard<std::mutex> l(m_);
            q_.push_back(std::move(fn));
        }
        const uint64_t one = 1;
        (void)!::write(fd_, &one, sizeof one);
    }
    void drain()
    {
        uint64_t v;
        (void)!::read(fd_, &v, sizeof v);
        std::deque<std::function<void()>> q;
        {
            std::lock_guard<std::mutex> l(m_);
            q.swap(q_);
        }
        for (auto &fn : q)
            try {
                fn();
            } catch (const std::exception &e) {
                ESCA_ERROR("loop task failed: %s", e.what());
            }
    }

private:
    int fd_;
    std::mutex m_;
    std::deque<std::function<void()>> q_;
};

/// One thread for transport calls, in order.
class Worker {
public:
    Worker() : thread_([this] { run(); }) {}
    ~Worker()
    {
        {
            std::lock_guard<std::mutex> l(m_);
            stop_ = true;
        }
        cv_.notify_one();
        thread_.join();
    }
    void post(std::function<void()> job)
    {
        {
            std::lock_guard<std::mutex> l(m_);
            jobs_.push_back(std::move(job));
        }
        cv_.notify_one();
    }

private:
    void run()
    {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> l(m_);
                cv_.wait(l, [this] { return stop_ || !jobs_.empty(); });
                if (stop_)
                    return;
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            job();
        }
    }
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> jobs_;
    bool stop_ = false;
    std::thread thread_;
};

/// Transport over esca-busd and esca-bled, used on the worker thread only.
class DbusTransport : public Transport {
public:
    DbusTransport(sdbus::IConnection &bus, mqtt::Client *mqtt)
        : bus_(sdbus::createProxy(bus, sdbus::ServiceName { "vn.sparc.esca.Bus1" }, sdbus::ObjectPath { "/vn/sparc/esca/Bus1" })),
          ble_(sdbus::createProxy(bus, sdbus::ServiceName { "vn.sparc.esca.Ble1" }, sdbus::ObjectPath { "/vn/sparc/esca/Ble1" })),
          mqtt_(mqtt)
    {
    }
    std::vector<uint16_t> modbusRead(const std::string &port, uint8_t unit, const std::string &table, uint16_t addr,
                                     uint16_t count) override
    {
        std::vector<uint16_t> v;
        bus_->callMethod("ModbusRead").onInterface(kBus).withTimeout(std::chrono::seconds(2))
            .withArguments(port, unit, table, addr, count).storeResultsTo(v);
        return v;
    }
    void modbusWrite(const std::string &port, uint8_t unit, const std::string &table, uint16_t addr,
                     const std::vector<uint16_t> &values) override
    {
        bus_->callMethod("ModbusWrite").onInterface(kBus).withTimeout(std::chrono::seconds(2))
            .withArguments(port, unit, table, addr, values);
    }
    bool gpioGet(const std::string &line) override
    {
        bool v = false;
        bus_->callMethod("GpioGet").onInterface(kBus).withArguments(line).storeResultsTo(v);
        return v;
    }
    void gpioSet(const std::string &line, bool value) override
    {
        bus_->callMethod("GpioSet").onInterface(kBus).withArguments(line, value);
    }
    std::vector<uint8_t> i2c(const std::string &port, uint16_t addr, const std::vector<uint8_t> &write,
                             uint32_t readLen) override
    {
        std::vector<uint8_t> v;
        bus_->callMethod("I2cTransfer").onInterface(kBus).withArguments(port, addr, write, readLen).storeResultsTo(v);
        return v;
    }
    std::vector<uint8_t> bleRead(const std::string &addr, const std::string &uuid) override
    {
        std::vector<uint8_t> v;
        ble_->callMethod("ReadChar").onInterface(kBle).withTimeout(std::chrono::seconds(5))
            .withArguments(addr, uuid).storeResultsTo(v);
        return v;
    }
    void bleWrite(const std::string &addr, const std::string &uuid, const std::vector<uint8_t> &value) override
    {
        ble_->callMethod("WriteChar").onInterface(kBle).withTimeout(std::chrono::seconds(5)).withArguments(addr, uuid, value);
    }
    void bleSubscribe(const std::string &addr, const std::string &uuid)
    {
        ble_->callMethod("Subscribe").onInterface(kBle).withTimeout(std::chrono::seconds(10)).withArguments(addr, uuid);
    }
    void mqttPublish(const std::string &topic, const std::string &payload) override
    {
        if (!mqtt_ || !mqtt_->publish(topic, payload))
            throw std::runtime_error("local MQTT broker not connected");
    }

private:
    static inline const sdbus::InterfaceName kBus { "vn.sparc.esca.Bus1" };
    static inline const sdbus::InterfaceName kBle { "vn.sparc.esca.Ble1" };
    std::unique_ptr<sdbus::IProxy> bus_, ble_;
    mqtt::Client *mqtt_;
};

sdbus::Variant toVariant(const json &v)
{
    if (v.is_boolean())
        return sdbus::Variant(v.get<bool>());
    if (v.is_number_integer())
        return sdbus::Variant(v.get<int64_t>());
    if (v.is_number())
        return sdbus::Variant(v.get<double>());
    if (v.is_string())
        return sdbus::Variant(v.get<std::string>());
    return sdbus::Variant(v.dump());
}

json fromVariant(const sdbus::Variant &v)
{
    const std::string t = v.peekValueType();
    if (t == "b") return v.get<bool>();
    if (t == "y") return v.get<uint8_t>();
    if (t == "n") return v.get<int16_t>();
    if (t == "q") return v.get<uint16_t>();
    if (t == "i") return v.get<int32_t>();
    if (t == "u") return v.get<uint32_t>();
    if (t == "x") return v.get<int64_t>();
    if (t == "t") return v.get<uint64_t>();
    if (t == "d") return v.get<double>();
    if (t == "s") return v.get<std::string>();
    error::raise(error::InvalidArgument, "unsupported value type " + t);
}

struct PropValue {
    json value;
    uint64_t tsMs = 0;
    Clock::time_point at {};
};

struct Device {
    Thing thing;
    const Profile *profile = nullptr;
    std::string state = "unknown"; ///< unknown, online, offline, disabled
    std::map<std::string, PropValue> values;
    bool dirty = false;
    Clock::time_point lastReport {};
};

void writeJsonAtomic(const fs::path &p, const json &j)
{
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream out(tmp);
        out << j.dump(2) << '\n';
        out.flush();
        if (!out)
            throw std::runtime_error("cannot write " + tmp.string());
    }
    fs::rename(tmp, p);
}

} // namespace

int main(int argc, char **argv)
try {
    Service svc({ "iot", "vn.sparc.esca.Iot1" }, argc, argv);
    const auto &cfg = svc.config();
    auto &bus = svc.bus();

    std::vector<std::string> profileDirs { "/usr/share/esca/iot/profiles", "/etc/esca/iot/profiles" };
    if (auto d = cfg.find("iot.profiles_dir"))
        profileDirs = { *d };
    const auto profiles = loadProfiles(profileDirs);
    const fs::path stateDir = cfg.get("iot.state_dir", "/var/lib/esca/iot");
    const bool guarded = cfg.getBool("iot.guard", true);
    const auto reportEvery = std::chrono::seconds(cfg.getInt("uplink.status_interval_s", 60));
    const std::string self = userOf(getuid());

    LoopQueue loop;
    svc.watchFd(loop.fd(), EPOLLIN, [&](uint32_t) { loop.drain(); });

    // The local broker for field MQTT devices.
    std::unique_ptr<mqtt::Client> mqttClient;
    std::function<void(const std::string &, const std::string &)> onMqtt;
    if (cfg.getBool("mqtt.enabled", true))
        mqttClient = std::make_unique<mqtt::Client>(
            cfg.get("mqtt.host", "127.0.0.1"), static_cast<uint16_t>(cfg.getInt("mqtt.port", 1883)),
            cfg.get("mqtt.client_id", "esca-iotd"),
            [&](const std::string &topic, const std::string &payload) {
                loop.post([&, topic, payload] {
                    if (onMqtt)
                        onMqtt(topic, payload);
                });
            },
            [&](bool up, const std::string &why) {
                loop.post([up, why] {
                    ESCA_EVENT(up ? log::Level::Info : log::Level::Warning, "mqtt", "local broker %s %s",
                               up ? "connected" : "lost:", why.c_str());
                });
            });

    auto workerBus = svc.sessionBus() ? sdbus::createSessionBusConnection() : sdbus::createSystemBusConnection();
    DbusTransport transport(*workerBus, mqttClient.get());
    Worker worker;

    std::map<std::string, Device> devices;
    PollScheduler scheduler(cfg.getInt("poll.max_busy_pct", 70) / 100.0,
                            std::chrono::seconds(cfg.getInt("poll.retry_s", 30)));
    RuleEngine rules(std::chrono::seconds(cfg.getInt("rules.min_interval_s", 10)));

    auto object = sdbus::createObject(bus, svc.objectPath());
    const auto iface = svc.interfaceName();
    GuardClient guard(bus);
    auto cloud = sdbus::createProxy(bus, sdbus::ServiceName { "vn.sparc.esca.Cloud1" }, sdbus::ObjectPath { "/vn/sparc/esca/Cloud1" });
    const sdbus::InterfaceName cloudIface { "vn.sparc.esca.Cloud1" };

    auto saveThings = [&] {
        json a = json::array();
        for (const auto &[id, d] : devices)
            a.push_back(toJson(d.thing));
        writeJsonAtomic(stateDir / "things.json", a);
    };
    auto saveRules = [&] {
        json a = json::array();
        for (const auto &[id, r] : rules.rules())
            a.push_back(toJson(r));
        writeJsonAtomic(stateDir / "rules.json", a);
    };
    auto event = [&](const std::string &id, const std::string &name, const json &data) {
        std::map<std::string, sdbus::Variant> d;
        for (const auto &[k, v] : data.items())
            d[k] = toVariant(v);
        object->emitSignal("Event").onInterface(iface).withArguments(id, name, d);
        try {
            json body = data;
            body["device"] = id;
            cloud->callMethod("ReportEvent").onInterface(cloudIface).withArguments(std::string("iot"), name, body.dump()).dontExpectReply();
        } catch (const sdbus::Error &) {
        }
    };
    auto setState = [&](Device &d, const std::string &state) {
        if (d.state == state)
            return;
        d.state = state;
        d.dirty = true;
        object->emitSignal("DeviceStateChanged").onInterface(iface).withArguments(d.thing.id, state);
        if (state == "offline" || state == "online")
            event(d.thing.id, state, { { "name", d.thing.name } });
    };

    // A lookup of "thing.prop" for rules.
    Expr::Lookup lookup = [&](const std::string &name) -> std::optional<double> {
        const auto dot = name.rfind('.');
        if (dot == std::string::npos)
            return std::nullopt;
        const auto d = devices.find(name.substr(0, dot));
        if (d == devices.end() || d->second.state == "offline")
            return std::nullopt;
        const auto v = d->second.values.find(name.substr(dot + 1));
        if (v == d->second.values.end())
            return std::nullopt;
        const json &x = v->second.value;
        if (x.is_boolean())
            return x.get<bool>() ? 1.0 : 0.0;
        if (x.is_number())
            return x.get<double>();
        return std::nullopt;
    };

    /// done(error name or nullptr, message).
    using Done = std::function<void(const char *, const std::string &)>;
    std::function<void(const std::string &, const std::string &, const json &, const std::string &, Done)> command;
    std::function<void(const std::vector<Firing> &)> fire = [&](const std::vector<Firing> &fs) {
        for (const auto &f : fs) {
            command(f.device, f.command, f.args, self, [&, rule = f.rule](const char *, const std::string &err) {
                auto &r = rules.rules()[rule];
                r.lastResult = err.empty() ? "fired" : "blocked: " + err;
                object->emitSignal("RuleFired").onInterface(iface).withArguments(rule, err.empty(), err);
                event("", "rule-fired", { { "rule", rule }, { "allowed", err.empty() }, { "reason", err } });
            });
        }
        for (const auto &id : rules.takeRateLimited()) {
            object->emitSignal("RuleFired").onInterface(iface).withArguments(id, false, std::string("rate-limited"));
        }
    };

    auto apply = [&](Device &d, const Values &vals) {
        const uint64_t ts = wallMs();
        const auto now = Clock::now();
        for (const auto &[prop, v] : vals) {
            auto &pv = d.values[prop];
            const bool changed = pv.value != v;
            pv.value = v;
            pv.tsMs = ts;
            pv.at = now;
            if (!changed)
                continue;
            d.dirty = true;
            object->emitSignal("PropertyChanged").onInterface(iface).withArguments(d.thing.id, prop, toVariant(v), ts);
            fire(rules.changed(d.thing.id + "." + prop, lookup, now));
        }
    };

    onMqtt = [&](const std::string &topic, const std::string &payload) {
        for (auto &[id, d] : devices)
            if (d.profile->transport == "mqtt-local" && d.thing.enabled) {
                const Values v = fromMqtt(d.thing, *d.profile, topic, payload);
                if (!v.empty()) {
                    setState(d, "online");
                    apply(d, v);
                }
            }
    };

    // The command path (SDD-22 Figure 5-3): mapping → guard → write → read back.
    command = [&](const std::string &id, const std::string &cmd, const json &argsIn, const std::string &caller,
                  Done doneFn) {
        const auto it = devices.find(id);
        if (it == devices.end())
            return doneFn(error::NotFound, "no device " + id);
        Device &d = it->second;
        std::vector<json> writes;
        json args = argsIn;
        if (cmd == "write") { // built in: {"property", "value"}
            if (!args.contains("property") || !args.contains("value"))
                return doneFn(error::InvalidArgument, "write needs property and value");
            writes.push_back({ { "property", args["property"] }, { "value", "value" } });
        } else {
            const Command *c = d.profile->command(cmd);
            if (!c)
                return doneFn(error::InvalidArgument, "profile " + d.profile->name + " has no command " + cmd);
            for (const auto &[a, type] : c->args)
                if (!args.contains(a))
                    return doneFn(error::InvalidArgument, "missing argument " + a);
            writes = c->writes;
        }
        if (guarded) {
            std::map<std::string, sdbus::Variant> ga { { "class", sdbus::Variant(d.profile->guardClass) },
                                                       { "command", sdbus::Variant(cmd) } };
            for (const auto &[k, v] : args.items())
                ga[k] = toVariant(v);
            const Decision dec = guard.check(caller, "iot.command", id, ga);
            if (!dec.allowed())
                return doneFn(error::Denied, dec.kind == Decision::Kind::Confirm ? "needs confirmation (" + dec.token + ")"
                                                                  : (dec.reason.empty() ? "refused by the guard" : dec.reason));
        }
        const Thing thing = d.thing;
        const Profile *profile = d.profile;
        worker.post([&, thing, profile, writes, args, doneFn] {
            std::string err;
            Values after;
            try {
                Expr::Lookup argLookup = [&args](const std::string &n) -> std::optional<double> {
                    if (!args.contains(n))
                        return std::nullopt;
                    const json &v = args[n];
                    if (v.is_boolean())
                        return v.get<bool>() ? 1.0 : 0.0;
                    if (v.is_number())
                        return v.get<double>();
                    return std::nullopt;
                };
                for (const auto &w : writes)
                    runWrite(thing, *profile, w, argLookup, transport);
                if (profile->transport != "mqtt-local")
                    after = pollThing(thing, *profile, transport);
            } catch (const std::exception &e) {
                err = e.what();
            }
            loop.post([&, id = thing.id, err, after, doneFn] {
                if (auto it2 = devices.find(id); it2 != devices.end() && !after.empty())
                    apply(it2->second, after);
                doneFn(err.empty() ? nullptr : error::Unavailable, err);
            });
        });
    };

    auto subscribeBle = [&](const Device &d) {
        const auto chars = bleNotifyChars(d.thing, *d.profile);
        if (chars.empty())
            return;
        const Thing thing = d.thing;
        worker.post([&, thing, chars] {
            for (const auto &c : chars)
                try {
                    transport.bleSubscribe(thing.params.at("addr").get<std::string>(), c);
                } catch (const std::exception &e) {
                    ESCA_WARN("BLE subscribe %s %s: %s", thing.id.c_str(), c.c_str(), e.what());
                }
        });
    };

    auto addDevice = [&](Thing t) -> Device & {
        const auto p = profiles.find(t.profile);
        if (p == profiles.end())
            throw std::invalid_argument("no profile " + t.profile);
        // Every mapping must resolve with the thing's parameters.
        for (const auto &prop : p->second.properties)
            substitute(prop.map, t.params);
        for (const auto &c : p->second.commands)
            for (const auto &w : c.writes)
                substitute(w, t.params);
        Device d;
        d.thing = t;
        d.profile = &p->second;
        d.state = t.enabled ? "unknown" : "disabled";
        auto &dev = devices[t.id] = std::move(d);
        if (t.enabled && dev.profile->pollMs > 0) {
            const std::string port = t.params.value("port", dev.profile->transport);
            scheduler.add(t.id, port, std::chrono::milliseconds(dev.profile->pollMs),
                          pollCostUs(t, *dev.profile, t.params.value("baud", 9600u)), Clock::now());
        }
        if (t.enabled && mqttClient)
            for (const auto &topic : mqttTopics(t, *dev.profile))
                mqttClient->subscribe(topic);
        if (t.enabled)
            subscribeBle(dev);
        return dev;
    };

    // --- restore -----------------------------------------------------------------
    try {
        std::ifstream in(stateDir / "things.json");
        if (in)
            for (const auto &j : json::parse(in))
                try {
                    addDevice(thingFrom(j));
                } catch (const std::exception &e) {
                    ESCA_WARN("thing %s not restored: %s", j.value("id", "?").c_str(), e.what());
                }
        std::ifstream rin(stateDir / "rules.json");
        if (rin)
            for (const auto &j : json::parse(rin))
                try {
                    rules.set(ruleFrom(j));
                } catch (const std::exception &e) {
                    ESCA_WARN("rule not restored: %s", e.what());
                }
    } catch (const std::exception &e) {
        ESCA_ERROR("state in %s unreadable: %s", stateDir.c_str(), e.what());
        svc.setState(ServiceState::Degraded, "saved things or rules unreadable");
    }
    ESCA_INFO("%zu profiles, %zu things, %zu rules", profiles.size(), devices.size(), rules.rules().size());

    // --- polling -----------------------------------------------------------------
    svc.every(std::chrono::milliseconds(50), [&] {
        const auto now = Clock::now();
        for (const auto &id : scheduler.due(now)) {
            const auto it = devices.find(id);
            if (it == devices.end())
                continue;
            const Thing thing = it->second.thing;
            const Profile *profile = it->second.profile;
            worker.post([&, thing, profile] {
                Values v;
                std::string err;
                try {
                    v = pollThing(thing, *profile, transport);
                } catch (const std::exception &e) {
                    err = e.what();
                }
                loop.post([&, id = thing.id, v, err] {
                    const auto change = scheduler.done(id, err.empty(), Clock::now());
                    const auto d = devices.find(id);
                    if (d == devices.end())
                        return;
                    if (err.empty()) {
                        setState(d->second, "online");
                        apply(d->second, v);
                    } else {
                        ESCA_DEBUG("poll %s: %s", id.c_str(), err.c_str());
                        if (change && *change)
                            setState(d->second, "offline");
                    }
                });
            });
        }
    });
    svc.every(std::chrono::seconds(1), [&] { fire(rules.tick(lookup, Clock::now())); });

    // --- uplink: status per thing at most once per interval ------------------------
    svc.every(std::chrono::seconds(5), [&] {
        const auto now = Clock::now();
        for (auto &[id, d] : devices) {
            if (!d.dirty || now - d.lastReport < reportEvery)
                continue;
            json values = json::object();
            for (const auto &[k, v] : d.values)
                values[k] = v.value;
            try {
                cloud->callMethod("ReportStatus").onInterface(cloudIface)
                    .withArguments(std::string("iot"),
                                   json({ { "device", id }, { "name", d.thing.name }, { "state", d.state }, { "values", values } }).dump())
                    .dontExpectReply();
            } catch (const sdbus::Error &) {
            }
            d.dirty = false;
            d.lastReport = now;
        }
    });

    // --- BLE notifications ---------------------------------------------------------
    auto ble = sdbus::createProxy(bus, sdbus::ServiceName { "vn.sparc.esca.Ble1" }, sdbus::ObjectPath { "/vn/sparc/esca/Ble1" });
    ble->uponSignal("Notification").onInterface("vn.sparc.esca.Ble1")
        .call([&](const std::string &addr, const std::string &uuid, const std::vector<uint8_t> &value) {
            for (auto &[id, d] : devices)
                if (d.profile->transport == "ble" && d.thing.enabled && d.thing.params.value("addr", "") == addr) {
                    const Values v = fromBle(d.thing, *d.profile, uuid, value);
                    if (!v.empty()) {
                        setState(d, "online");
                        apply(d, v);
                    }
                }
        });
    ble->uponSignal("ConnectionChanged").onInterface("vn.sparc.esca.Ble1").call([&](const std::string &addr, bool up) {
        for (auto &[id, d] : devices)
            if (d.profile->transport == "ble" && d.thing.params.value("addr", "") == addr) {
                setState(d, up ? "online" : "offline");
                if (up)
                    subscribeBle(d);
            }
    });

    // --- D-Bus API ---------------------------------------------------------------
    auto caller = [&] { return userOf(object->getCurrentlyProcessedMessage().getCredsUid()); };
    auto device = [&](const std::string &id) -> Device & {
        const auto it = devices.find(id);
        if (it == devices.end())
            error::raise(error::NotFound, "no device " + id);
        return it->second;
    };

    object->addVTable(
        sdbus::registerMethod("ListProfiles").implementedAs([&] {
            std::vector<std::string> out;
            for (const auto &[n, p] : profiles)
                out.push_back(n);
            return out;
        }),
        sdbus::registerMethod("ListDevices").implementedAs([&] {
            std::vector<sdbus::Struct<std::string, std::string, std::string, std::string>> out;
            for (const auto &[id, d] : devices)
                out.emplace_back(id, d.thing.name, d.thing.profile, d.state);
            return out;
        }),
        sdbus::registerMethod("GetDevice").implementedAs([&](const std::string &id) {
            const Device &d = device(id);
            json props = json::object();
            const auto now = Clock::now();
            for (const auto &prop : d.profile->properties) {
                json e { { "type", prop.type }, { "unit", prop.unit }, { "access", prop.writable ? "rw" : "r" } };
                if (const auto v = d.values.find(prop.name); v != d.values.end()) {
                    e["value"] = v->second.value;
                    e["ts"] = v->second.tsMs;
                    const auto period = std::chrono::milliseconds(d.profile->pollMs);
                    e["stale"] = d.state == "offline" || (period.count() > 0 && now - v->second.at > 3 * period);
                }
                props[prop.name] = e;
            }
            json cmds = json::array();
            for (const auto &c : d.profile->commands)
                cmds.push_back({ { "name", c.name }, { "args", c.args } });
            std::map<std::string, sdbus::Variant> out {
                { "id", sdbus::Variant(d.thing.id) },
                { "name", sdbus::Variant(d.thing.name) },
                { "profile", sdbus::Variant(d.thing.profile) },
                { "label", sdbus::Variant(d.profile->label) },
                { "transport", sdbus::Variant(d.profile->transport) },
                { "state", sdbus::Variant(d.state) },
                { "params", sdbus::Variant(d.thing.params.dump()) },
                { "properties", sdbus::Variant(props.dump()) },
                { "commands", sdbus::Variant(cmds.dump()) },
            };
            return out;
        }),
        sdbus::registerMethod("AddDevice").implementedAs([&](const std::map<std::string, sdbus::Variant> &spec) {
            Thing t;
            json params = json::object();
            for (const auto &[k, v] : spec) {
                if (k == "id")
                    t.id = v.get<std::string>();
                else if (k == "name")
                    t.name = v.get<std::string>();
                else if (k == "profile")
                    t.profile = v.get<std::string>();
                else if (k == "enabled")
                    t.enabled = v.get<bool>();
                else
                    params[k] = fromVariant(v);
            }
            if (t.profile.empty())
                error::raise(error::InvalidArgument, "profile is required");
            if (t.id.empty()) {
                for (int n = 1;; ++n)
                    if (!devices.count(t.profile + "-" + std::to_string(n))) {
                        t.id = t.profile + "-" + std::to_string(n);
                        break;
                    }
            }
            if (devices.count(t.id))
                error::raise(error::Busy, "device " + t.id + " exists");
            if (t.id.find_first_of(" .") != std::string::npos)
                error::raise(error::InvalidArgument, "a device id has no spaces or dots");
            if (t.name.empty())
                t.name = t.id;
            t.params = params;
            try {
                addDevice(t);
            } catch (const std::invalid_argument &e) {
                devices.erase(t.id);
                error::raise(error::InvalidArgument, e.what());
            }
            saveThings();
            ESCA_EVENT(log::Level::Info, "device-added", "%s (%s) by %s", t.id.c_str(), t.profile.c_str(), caller().c_str());
            return t.id;
        }),
        sdbus::registerMethod("RemoveDevice").implementedAs([&](const std::string &id) {
            device(id);
            scheduler.remove(id);
            devices.erase(id);
            saveThings();
        }),
        sdbus::registerMethod("Read").implementedAs([&](const std::string &id, const std::string &prop) {
            const Device &d = device(id);
            if (!d.profile->property(prop))
                error::raise(error::NotFound, id + " has no property " + prop);
            const auto v = d.values.find(prop);
            if (v == d.values.end())
                error::raise(error::Unavailable, id + "." + prop + " has not been read yet");
            return std::make_tuple(toVariant(v->second.value), v->second.tsMs);
        }),
        sdbus::registerMethod("Command").implementedAs([&](sdbus::Result<> &&result, const std::string &id, const std::string &cmd,
                                                            const std::map<std::string, sdbus::Variant> &args) {
            device(id);
            json a = json::object();
            for (const auto &[k, v] : args)
                a[k] = fromVariant(v);
            auto r = std::make_shared<sdbus::Result<>>(std::move(result));
            const std::string who = caller();
            command(id, cmd, a, who, [r, id, cmd, who](const char *name, const std::string &err) {
                ESCA_EVENT(name ? log::Level::Warning : log::Level::Info, "command", "%s.%s by %s: %s", id.c_str(),
                           cmd.c_str(), who.c_str(), name ? err.c_str() : "done");
                if (!name)
                    r->returnResults();
                else
                    r->returnError(sdbus::Error(sdbus::Error::Name { name }, err));
            });
        }),
        sdbus::registerMethod("ListRules").implementedAs([&] {
            std::vector<sdbus::Struct<std::string, std::string, bool, std::string>> out;
            for (const auto &[id, r] : rules.rules())
                out.emplace_back(id, r.name, r.enabled, r.lastResult);
            return out;
        }),
        sdbus::registerMethod("SetRule").implementedAs([&](const std::map<std::string, sdbus::Variant> &spec) {
            json j = json::object();
            json then = json::object();
            for (const auto &[k, v] : spec) {
                if (k == "device" || k == "command")
                    then[k] = v.get<std::string>();
                else if (k == "args")
                    then["args"] = json::parse(v.get<std::string>());
                else
                    j[k] = fromVariant(v);
            }
            j["then"] = then;
            try {
                Rule r = ruleFrom(j);
                const auto d = devices.find(r.device);
                if (d == devices.end())
                    error::raise(error::InvalidArgument, "no device " + r.device);
                if (r.command != "write" && !d->second.profile->command(r.command))
                    error::raise(error::InvalidArgument, r.device + " has no command " + r.command);
                const std::string id = r.id;
                const auto names = r.when.names();
                rules.set(std::move(r));
                saveRules();
                // A condition already true fires now, not on the next change.
                for (const auto &n : names)
                    fire(rules.changed(n, lookup, Clock::now()));
                return id;
            } catch (const std::invalid_argument &e) {
                error::raise(error::InvalidArgument, e.what());
            } catch (const json::exception &e) {
                error::raise(error::InvalidArgument, e.what());
            }
        }),
        sdbus::registerMethod("RemoveRule").implementedAs([&](const std::string &id) {
            if (!rules.remove(id))
                error::raise(error::NotFound, "no rule " + id);
            saveRules();
        }),
        sdbus::registerMethod("EnableRule").implementedAs([&](const std::string &id, bool on) {
            if (!rules.enable(id, on))
                error::raise(error::NotFound, "no rule " + id);
            saveRules();
        }),
        sdbus::registerSignal("PropertyChanged").withParameters<std::string, std::string, sdbus::Variant, uint64_t>(),
        sdbus::registerSignal("DeviceStateChanged").withParameters<std::string, std::string>(),
        sdbus::registerSignal("Event").withParameters<std::string, std::string, std::map<std::string, sdbus::Variant>>(),
        sdbus::registerSignal("RuleFired").withParameters<std::string, bool, std::string>())
        .forInterface(iface);

    const int r = svc.run();
    mqttClient.reset();
    return r;
} catch (const std::exception &e) {
    std::fprintf(stderr, "esca-iotd: fatal: %s\n", e.what());
    return 1;
}
