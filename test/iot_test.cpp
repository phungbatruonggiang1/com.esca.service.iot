// Tests of the IoT logic that needs neither a bus nor devices.

#include <algorithm>
#include <map>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "adapters.hpp"
#include "check.hpp"
#include "expr.hpp"
#include "mqtt.hpp"
#include "profile.hpp"
#include "rules.hpp"
#include "scheduler.hpp"

using namespace esca::iot;
using nlohmann::json;
using namespace std::chrono;

namespace {

/// Records calls; Modbus registers come from a map per table.
struct FakeTransport : Transport {
    std::map<std::string, std::map<uint16_t, uint16_t>> regs;
    std::vector<std::string> calls;
    bool dead = false;
    std::vector<uint16_t> modbusRead(const std::string &port, uint8_t unit, const std::string &table, uint16_t addr,
                                     uint16_t count) override
    {
        if (dead)
            throw std::runtime_error("timeout");
        calls.push_back("read " + port + " " + std::to_string(unit) + " " + table + " " + std::to_string(addr) + " " +
                        std::to_string(count));
        std::vector<uint16_t> v;
        for (uint16_t i = 0; i < count; ++i)
            v.push_back(regs[table][addr + i]);
        return v;
    }
    void modbusWrite(const std::string &, uint8_t, const std::string &table, uint16_t addr,
                     const std::vector<uint16_t> &values) override
    {
        std::string s = "write " + table + " " + std::to_string(addr);
        for (auto v : values) {
            s += " " + std::to_string(v);
            regs[table][addr++] = v;
        }
        calls.push_back(s);
    }
    bool gpioGet(const std::string &line) override { return line == "dio.in1"; }
    void gpioSet(const std::string &line, bool v) override { calls.push_back("gpio " + line + " " + (v ? "1" : "0")); }
    std::vector<uint8_t> i2c(const std::string &, uint16_t addr, const std::vector<uint8_t> &w, uint32_t n) override
    {
        calls.push_back("i2c " + std::to_string(addr) + " w" + std::to_string(w.size()) + " r" + std::to_string(n));
        return std::vector<uint8_t>(n, 0x01);
    }
    std::vector<uint8_t> bleRead(const std::string &, const std::string &) override { return { 0x34, 0x12 }; }
    void bleWrite(const std::string &, const std::string &uuid, const std::vector<uint8_t> &v) override
    {
        calls.push_back("ble " + uuid + " " + std::to_string(v.size()));
    }
    void mqttPublish(const std::string &topic, const std::string &payload) override
    {
        calls.push_back("mqtt " + topic + " " + payload);
    }
};

const char *kRelay = R"({
    "profile": "modbus-relay-4ch", "transport": "modbus", "poll_ms": 1000,
    "properties": [
        {"name": "ch1", "type": "bool", "access": "rw", "coil": 0},
        {"name": "ch2", "type": "bool", "access": "rw", "coil": 1},
        {"name": "ch4", "type": "bool", "access": "rw", "coil": 3},
        {"name": "temp", "type": "float", "unit": "°C", "input": 10, "signed": true, "scale": 0.1},
        {"name": "energy", "type": "int", "input": 20, "words": 2},
        {"name": "far", "type": "int", "input": 100}
    ],
    "commands": [{"name": "set", "args": {"channel": "int", "on": "bool"},
                  "write": {"coil": "channel - 1", "value": "on"}}],
    "guard": {"class": "actuator", "confirm": false}
})";

Thing relayThing()
{
    Thing t;
    t.id = "relay1";
    t.profile = "modbus-relay-4ch";
    t.params = { { "port", "rs485-0" }, { "unit", 3 } };
    return t;
}

Expr::Lookup from(std::map<std::string, double> m)
{
    return [m](const std::string &n) -> std::optional<double> {
        const auto it = m.find(n);
        if (it == m.end())
            return std::nullopt;
        return it->second;
    };
}

} // namespace

TEST("expressions: arithmetic, comparisons, logic, names")
{
    auto v = [](const std::string &e, std::map<std::string, double> m = {}) { return Expr::parse(e).eval(from(m)); };
    CHECK(*v("1 + 2 * 3") == 7);
    CHECK(*v("(1 + 2) * 3") == 9);
    CHECK(*v("channel-1", { { "channel", 3 } }) == 2);
    CHECK(*v("cabin.temp > 35", { { "cabin.temp", 36 } }) == 1);
    CHECK(*v("cabin.temp >= 35 && !door.open", { { "cabin.temp", 35 }, { "door.open", 0 } }) == 1);
    CHECK(*v("a < 1 || b", { { "a", 5 }, { "b", 0 } }) == 0);
    CHECK(*v("true") == 1 && *v("-2 + 1") == -1 && *v("7 % 4") == 3);
    CHECK(!v("x + 1"));                       // unknown name
    CHECK(!v("1 / 0"));
    CHECK(*v("0 && x") == 0);                 // short circuit over unknowns
    CHECK(*v("relay-a.ch1 == 1", { { "relay-a.ch1", 1 } }) == 1);
    CHECK((Expr::parse("a.b > c * 2").names() == std::set<std::string> { "a.b", "c" }));
    CHECK_THROWS(Expr::parse("1 +"));
    CHECK_THROWS(Expr::parse("(1"));
    CHECK_THROWS(Expr::parse("1 2"));
}

TEST("profiles parse; bad ones are refused")
{
    const Profile p = parseProfile(json::parse(kRelay));
    CHECK(p.transport == "modbus" && p.pollMs == 1000 && p.properties.size() == 6);
    CHECK(p.property("ch1")->writable && !p.property("temp")->writable && p.property("temp")->unit == "°C");
    CHECK(p.property("temp")->map.value("input", 0) == 10 && !p.property("temp")->map.contains("name"));
    CHECK(p.command("set")->writes.size() == 1 && p.command("set")->args.at("channel") == "int");
    CHECK_THROWS(parseProfile(json::parse(R"({"profile": "x", "transport": "zigbee"})")));
    CHECK_THROWS(parseProfile(json::parse(R"({"profile": "x", "transport": "gpio", "properties": [{"name": "a", "type": "blob"}]})")));
}

TEST("parameters are substituted, keeping types for whole values")
{
    const json params { { "line", "dio.out1" }, { "unit", 3 }, { "topic", "field/fan" } };
    const json out = substitute(json::parse(R"({"line": "${line}", "u": "${unit}", "t": "${topic}/state", "n": [ "${unit}x" ]})"), params);
    CHECK(out["line"] == "dio.out1" && out["u"] == 3 && out["t"] == "field/fan/state" && out["n"][0] == "3x");
    CHECK_THROWS(substitute(json("${missing}"), params));
}

TEST("byte and register codecs")
{
    CHECK(decodeBytes({ 0x34, 0x12 }, "u16le") == 0x1234);
    CHECK(decodeBytes({ 0x12, 0x34 }, "u16be") == 0x1234);
    CHECK(decodeBytes({ 0xFF, 0xFE }, "s16be") == -2);
    CHECK(decodeBytes({ 0x9C }, "s8") == -100);
    CHECK(decodeBytes({ 0, 0, 0x80, 0x3F }, "f32le") == 1.0);
    CHECK(decodeBytes({ 9, 0x34, 0x12 }, "u16le", 1) == 0x1234);
    CHECK((encodeBytes(-2, "s16le") == std::vector<uint8_t> { 0xFE, 0xFF }));
    CHECK((encodeBytes(1.0, "f32be") == std::vector<uint8_t> { 0x3F, 0x80, 0, 0 }));
    CHECK_THROWS(decodeBytes({ 1 }, "u16le"));
    CHECK_THROWS(formatSize("u24"));
    CHECK(decodeWords({ 0x0001, 0x0002 }, 0, 2, false, "big") == 65538);
    CHECK(decodeWords({ 0x0002, 0x0001 }, 0, 2, false, "little") == 65538);
    CHECK(decodeWords({ 0xFFFF }, 0, 1, true, "big") == -1);
    CHECK((encodeWords(65538, 2, "big") == std::vector<uint16_t> { 1, 2 }));
    CHECK(scaled(215, json { { "scale", 0.1 } }) > 21.49 && unscaled(21.5, json { { "scale", 0.1 } }) > 214.9);
}

TEST("modbus polling groups neighbouring registers")
{
    const Profile p = parseProfile(json::parse(kRelay));
    FakeTransport tr;
    tr.regs["coil"] = { { 0, 1 }, { 1, 0 }, { 3, 1 } };
    tr.regs["input"] = { { 10, 0xFF38 }, { 20, 0x0001 }, { 21, 0x0000 }, { 100, 7 } };
    const Values v = pollThing(relayThing(), p, tr);
    CHECK(v.at("ch1") == true && v.at("ch2") == false && v.at("ch4") == true);
    CHECK(v.at("temp").get<double>() < -19.99 && v.at("temp").get<double>() > -20.01);
    CHECK(v.at("energy") == 65536 && v.at("far") == 7);
    // Coils 0-3 in one read; inputs 10..21 in one (gap 8 allowed? 10→20 is 9 apart: two reads); 100 alone.
    int reads = 0;
    for (const auto &c : tr.calls)
        reads += c.rfind("read", 0) == 0;
    CHECK(tr.calls[0] == "read rs485-0 3 coil 0 4");
    CHECK(reads == 4);
}

TEST("commands evaluate arguments and write through the mapping")
{
    const Profile p = parseProfile(json::parse(kRelay));
    FakeTransport tr;
    const Thing t = relayThing();
    runWrite(t, p, p.command("set")->writes[0], from({ { "channel", 2 }, { "on", 1 } }), tr);
    CHECK(tr.calls.back() == "write coil 1 1");
    runWrite(t, p, json { { "property", "ch4" }, { "value", "value" } }, from({ { "value", 0 } }), tr);
    CHECK(tr.calls.back() == "write coil 3 0");
    CHECK_THROWS(runWrite(t, p, json { { "property", "temp" }, { "value", 1 } }, from({}), tr)); // read-only
    CHECK_THROWS(runWrite(t, p, json { { "coil", "channel - 1" }, { "value", 1 } }, from({}), tr)); // no channel
}

TEST("gpio, i2c, ble and mqtt adapters")
{
    FakeTransport tr;
    const Profile g = parseProfile(json::parse(R"({"profile": "dio-switch", "transport": "gpio", "poll_ms": 200,
        "properties": [{"name": "state", "type": "bool", "line": "${line}"}],
        "commands": [{"name": "set", "args": {"on": "bool"}, "write": {"line": "${line}", "value": "on"}}]})"));
    Thing tg;
    tg.id = "sw";
    tg.profile = g.name;
    tg.params = { { "line", "dio.in1" } };
    CHECK(pollThing(tg, g, tr).at("state") == true);
    runWrite(tg, g, g.command("set")->writes[0], from({ { "on", 1 } }), tr);
    CHECK(tr.calls.back() == "gpio dio.in1 1");

    const Profile i = parseProfile(json::parse(R"({"profile": "i2c-temp", "transport": "i2c", "poll_ms": 1000,
        "properties": [{"name": "t", "reg": 0, "format": "s16be", "scale": 0.0078125}]})"));
    Thing ti;
    ti.id = "t1";
    ti.profile = i.name;
    ti.params = { { "port", "i2c-1" }, { "addr", 72 } };
    CHECK(pollThing(ti, i, tr).at("t").get<double>() == 0x0101 * 0.0078125);
    CHECK(tr.calls.back() == "i2c 72 w1 r2");

    const Profile b = parseProfile(json::parse(R"({"profile": "ble-thermo", "transport": "ble",
        "properties": [{"name": "temperature", "char": "2a6e", "format": "s16le", "scale": 0.01, "notify": true},
                       {"name": "battery", "type": "int", "char": "2a19", "format": "u8"}]})"));
    Thing tb;
    tb.id = "th";
    tb.profile = b.name;
    tb.params = { { "addr", "AA:BB" } };
    CHECK((bleNotifyChars(tb, b) == std::vector<std::string> { "2a6e" }));
    const Values bv = fromBle(tb, b, "2a6e", { 0x2A, 0x09 });
    CHECK(bv.at("temperature").get<double>() > 23.45 && bv.at("temperature").get<double>() < 23.47);
    CHECK(pollThing(tb, b, tr).at("battery") == 0x34); // the notified one is not read

    const Profile m = parseProfile(json::parse(R"({"profile": "mqtt-fan", "transport": "mqtt-local",
        "properties": [{"name": "on", "type": "bool", "topic": "${topic}/state", "json": "state"},
                       {"name": "rpm", "type": "int", "topic": "${topic}/rpm"}],
        "commands": [{"name": "set", "args": {"on": "bool"},
                      "write": {"topic": "${topic}/set", "payload": {"state": "=on"}}}]})"));
    Thing tm;
    tm.id = "fan";
    tm.profile = m.name;
    tm.params = { { "topic", "field/fan1" } };
    CHECK((mqttTopics(tm, m) == std::vector<std::string> { "field/fan1/state", "field/fan1/rpm" }));
    CHECK(fromMqtt(tm, m, "field/fan1/state", R"({"state": true})").at("on") == true);
    CHECK(fromMqtt(tm, m, "field/fan1/state", R"({"state": "ON"})").at("on") == true);
    CHECK(fromMqtt(tm, m, "field/fan1/rpm", "1200").at("rpm") == 1200);
    CHECK(fromMqtt(tm, m, "field/other", "1").empty());
    runWrite(tm, m, m.command("set")->writes[0], from({ { "on", 1 } }), tr);
    CHECK(tr.calls.back() == R"(mqtt field/fan1/set {"state":1.0})");
}

TEST("scheduler: one poll per port, 70 % budget, offline after 3 misses")
{
    PollScheduler s(0.7, seconds(30));
    const auto t0 = PollScheduler::Clock::now();
    s.add("a", "rs485-0", milliseconds(100), 50'000, t0); // 0.5 busy
    s.add("b", "rs485-0", milliseconds(100), 50'000, t0); // 1.0 busy in all
    s.add("c", "can", milliseconds(100), 1000, t0);
    CHECK(s.stretch("rs485-0") > 1.42 && s.stretch("rs485-0") < 1.43);
    auto d = s.due(t0);
    CHECK(d.size() == 2); // one of a/b, and c
    CHECK(s.due(t0).empty()); // the port is busy until done()
    const std::string first = d[0] == "c" ? d[1] : d[0];
    s.done(first, true, t0);
    // Stretched: next poll of the first at ~143 ms.
    CHECK(s.entry(first)->next - t0 >= milliseconds(142) && s.entry(first)->next - t0 <= milliseconds(143));
    const std::string other = first == "a" ? "b" : "a";
    CHECK((s.due(t0) == std::vector<std::string> { other }));
    // `other` misses three times in a row: offline, retried every 30 s.
    CHECK(!s.done(other, false, t0));
    for (int k = 1; k <= 2; ++k) {
        s.remove(first); // keep the port to `other` alone
        CHECK((s.due(t0 + seconds(k)) == std::vector<std::string> { other }));
        const auto change = s.done(other, false, t0 + seconds(k));
        CHECK(k == 1 ? !change : (change && *change));
    }
    CHECK(s.entry(other)->offline && s.entry(other)->next - (t0 + seconds(2)) == seconds(30));
    s.add(first, "rs485-0", milliseconds(100), 50'000, t0);
    CHECK(s.stretch("rs485-0") == 1.0); // the offline one no longer counts
    // After the retry period `other` is polled again and comes back online.
    // `first` (re-added, most overdue) goes first; the port is shared.
    CHECK((s.due(t0 + seconds(33)) == std::vector<std::string> { first }));
    s.done(first, true, t0 + seconds(33));
    CHECK((s.due(t0 + seconds(33)) == std::vector<std::string> { other }));
    const auto back = s.done(other, true, t0 + seconds(33));
    CHECK(back && !*back);
}

TEST("rules: edge, duration, rate limit, disable")
{
    RuleEngine eng(seconds(10));
    eng.set(ruleFrom(json::parse(R"({"id": "hot", "when": "cabin.temp > 35", "for_s": 60,
        "then": {"device": "fan", "command": "set", "args": {"on": true}}})")));
    eng.set(ruleFrom(json::parse(R"({"id": "now", "when": "door.open == 1",
        "then": {"device": "light", "command": "set", "args": {"on": true}}})")));
    std::map<std::string, double> v { { "cabin.temp", 30 }, { "door.open", 0 } };
    auto lk = [&v](const std::string &n) -> std::optional<double> {
        const auto it = v.find(n);
        return it == v.end() ? std::nullopt : std::optional<double>(it->second);
    };
    const auto t0 = RuleEngine::Clock::now();
    CHECK(eng.changed("cabin.temp", lk, t0).empty());
    v["cabin.temp"] = 36;
    CHECK(eng.changed("cabin.temp", lk, t0).empty());       // must hold 60 s
    CHECK(eng.tick(lk, t0 + seconds(59)).empty());
    auto f = eng.tick(lk, t0 + seconds(61));
    CHECK(f.size() == 1 && f[0].device == "fan" && f[0].args["on"] == true);
    CHECK(eng.tick(lk, t0 + seconds(70)).empty());          // once per edge
    v["door.open"] = 1;
    CHECK(eng.changed("door.open", lk, t0).size() == 1);
    v["door.open"] = 0;
    eng.changed("door.open", lk, t0 + seconds(1));
    v["door.open"] = 1;
    CHECK(eng.changed("door.open", lk, t0 + seconds(2)).empty()); // within 10 s
    CHECK((eng.takeRateLimited() == std::vector<std::string> { "now" }));
    v["door.open"] = 0;
    eng.changed("door.open", lk, t0 + seconds(12));
    v["door.open"] = 1;
    CHECK(eng.changed("door.open", lk, t0 + seconds(13)).size() == 1);
    CHECK(eng.enable("now", false));
    v["door.open"] = 0;
    eng.changed("door.open", lk, t0 + seconds(30));
    v["door.open"] = 1;
    CHECK(eng.changed("door.open", lk, t0 + seconds(31)).empty());
    CHECK_THROWS(ruleFrom(json::parse(R"({"when": "1 > 0", "then": {"device": "a", "command": "b"}})")));
    const json back = toJson(eng.rules().at("hot"));
    CHECK(back["when"] == "cabin.temp > 35" && back["for_s"] == 60);
}

TEST("mqtt packets byte for byte")
{
    const auto c = mqtt::connectPacket("esca", 30);
    CHECK((c == std::vector<uint8_t> { 0x10, 16, 0, 4, 'M', 'Q', 'T', 'T', 4, 0x02, 0, 30, 0, 4, 'e', 's', 'c', 'a' }));
    const auto s = mqtt::subscribePacket(1, { "a/b" });
    CHECK((s == std::vector<uint8_t> { 0x82, 8, 0, 1, 0, 3, 'a', '/', 'b', 1 }));
    const auto p = mqtt::publishPacket("t", "hi");
    CHECK((p == std::vector<uint8_t> { 0x30, 5, 0, 1, 't', 'h', 'i' }));
    // A 200-byte payload needs two length bytes.
    const auto big = mqtt::publishPacket("t", std::string(200, 'x'));
    CHECK(big[1] == (203 % 128 | 0x80) && big[2] == 1);
    std::vector<uint8_t> buf = big;
    buf.insert(buf.end(), p.begin(), p.begin() + 3); // and part of another
    auto pk = mqtt::takePackets(buf);
    CHECK(pk.size() == 1 && buf.size() == 3);
    std::string topic, payload;
    uint16_t id;
    CHECK(mqtt::parsePublish(pk[0], topic, payload, id) && topic == "t" && payload.size() == 200 && id == 0);
    buf.insert(buf.end(), p.begin() + 3, p.end());
    CHECK(mqtt::takePackets(buf).size() == 1 && buf.empty());
    CHECK(mqtt::topicMatches("a/+/c", "a/b/c") && !mqtt::topicMatches("a/+/c", "a/b/d"));
    CHECK(mqtt::topicMatches("a/#", "a/b/c") && mqtt::topicMatches("a/b", "a/b") && !mqtt::topicMatches("a/b", "a/b/c"));
}

int main() { return check::run_all(); }
