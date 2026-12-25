#include "adapters.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

using nlohmann::json;

namespace esca::iot {

namespace {

const char *kTables[] = { "coil", "discrete", "holding", "input" };

/// The Modbus table and address of a mapping, if it has one.
bool modbusAddress(const json &m, std::string &table, uint16_t &addr)
{
    for (const char *t : kTables)
        if (m.contains(t) && m[t].is_number()) {
            table = t;
            addr = m[t].get<uint16_t>();
            return true;
        }
    return false;
}

double number(const json &v, const Expr::Lookup &args)
{
    if (v.is_number())
        return v.get<double>();
    if (v.is_boolean())
        return v.get<bool>() ? 1 : 0;
    if (v.is_string()) {
        const auto r = Expr::parse(v.get<std::string>()).eval(args);
        if (!r)
            throw std::invalid_argument("cannot evaluate " + v.get<std::string>());
        return *r;
    }
    throw std::invalid_argument("a number or an expression is expected, not " + v.dump());
}

json templated(const json &j, const Expr::Lookup &args)
{
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (!s.empty() && s[0] == '=')
            return number(json(s.substr(1)), args);
        return j;
    }
    if (j.is_object()) {
        json out = json::object();
        for (const auto &[k, v] : j.items())
            out[k] = templated(v, args);
        return out;
    }
    return j;
}

std::string str(const json &m, const char *key)
{
    if (!m.contains(key))
        throw std::invalid_argument(std::string("mapping without ") + key);
    return m[key].is_string() ? m[key].get<std::string>() : m[key].dump();
}

} // namespace

json typed(const Property &p, double v)
{
    if (p.type == "bool")
        return v != 0;
    if (p.type == "int")
        return static_cast<int64_t>(std::llround(v));
    return v;
}

Values pollThing(const Thing &t, const Profile &p, Transport &tr)
{
    Values out;
    const json params = t.params;
    if (p.transport == "modbus") {
        const std::string port = params.at("port").get<std::string>();
        const uint8_t unit = params.at("unit").get<uint8_t>();
        // Group by table into runs of at most 120 registers with gaps of at most 8.
        struct Item {
            const Property *prop;
            uint16_t addr;
            unsigned words;
            json map;
        };
        std::map<std::string, std::vector<Item>> byTable;
        for (const auto &prop : p.properties) {
            const json m = substitute(prop.map, params);
            std::string table;
            uint16_t addr;
            if (!modbusAddress(m, table, addr))
                continue;
            byTable[table].push_back({ &prop, addr, m.value("words", 1u), m });
        }
        for (auto &[table, items] : byTable) {
            std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return a.addr < b.addr; });
            std::size_t i = 0;
            while (i < items.size()) {
                const uint16_t start = items[i].addr;
                uint16_t end = start + items[i].words;
                std::size_t j = i + 1;
                while (j < items.size() && items[j].addr <= end + 8 && items[j].addr + items[j].words - start <= 120) {
                    end = std::max<uint16_t>(end, items[j].addr + items[j].words);
                    ++j;
                }
                const auto regs = tr.modbusRead(port, unit, table, start, end - start);
                for (std::size_t k = i; k < j; ++k) {
                    const Item &it = items[k];
                    const double raw = decodeWords(regs, it.addr - start, it.words, it.map.value("signed", false),
                                                   it.map.value("word_order", "big"));
                    out[it.prop->name] = typed(*it.prop, scaled(raw, it.map));
                }
                i = j;
            }
        }
    } else if (p.transport == "gpio") {
        for (const auto &prop : p.properties) {
            const json m = substitute(prop.map, params);
            if (m.contains("line")) {
                const bool v = tr.gpioGet(m["line"].get<std::string>());
                out[prop.name] = typed(prop, (v != m.value("active_low", false)) ? 1 : 0);
            }
        }
    } else if (p.transport == "i2c") {
        const std::string port = params.at("port").get<std::string>();
        const uint16_t addr = params.at("addr").get<uint16_t>();
        for (const auto &prop : p.properties) {
            const json m = substitute(prop.map, params);
            if (!m.contains("reg"))
                continue;
            const std::string f = m.value("format", "u8");
            const auto b = tr.i2c(port, addr, { m["reg"].get<uint8_t>() }, static_cast<uint32_t>(formatSize(f)));
            out[prop.name] = typed(prop, scaled(decodeBytes(b, f), m));
        }
    } else if (p.transport == "ble") {
        const std::string addr = params.at("addr").get<std::string>();
        for (const auto &prop : p.properties) {
            const json m = substitute(prop.map, params);
            if (!m.contains("char") || m.value("notify", false))
                continue;
            const auto b = tr.bleRead(addr, m["char"].get<std::string>());
            out[prop.name] = typed(prop, scaled(decodeBytes(b, m.value("format", "u8"), m.value("byte", 0u)), m));
        }
    }
    return out;
}

void runWrite(const Thing &t, const Profile &p, const json &writeIn, const Expr::Lookup &args, Transport &tr)
{
    json w = substitute(writeIn, t.params);
    // {"property": "ch1", "value": ...}: write through the property's mapping.
    if (w.contains("property")) {
        const Property *prop = p.property(w["property"].get<std::string>());
        if (!prop)
            throw std::invalid_argument("no property " + w["property"].get<std::string>());
        if (!prop->writable)
            throw std::invalid_argument(prop->name + " is read-only");
        json merged = substitute(prop->map, t.params);
        merged["value"] = w.at("value");
        merged["_scaled"] = true;
        w = merged;
    }
    const json params = t.params;
    if (p.transport == "modbus") {
        std::string table;
        uint16_t addr = 0;
        bool found = false;
        for (const char *tb : kTables)
            if (w.contains(tb)) {
                table = tb;
                addr = static_cast<uint16_t>(number(w[tb], args));
                found = true;
                break;
            }
        if (!found)
            throw std::invalid_argument("modbus write without coil or holding");
        double v = number(w.at("value"), args);
        if (w.value("_scaled", false))
            v = unscaled(v, w);
        std::vector<uint16_t> regs;
        if (table == "coil")
            regs = { uint16_t(v != 0) };
        else
            regs = encodeWords(v, w.value("words", 1u), w.value("word_order", "big"));
        tr.modbusWrite(params.at("port").get<std::string>(), params.at("unit").get<uint8_t>(), table, addr, regs);
    } else if (p.transport == "gpio") {
        const bool v = number(w.at("value"), args) != 0;
        tr.gpioSet(str(w, "line"), v != w.value("active_low", false));
    } else if (p.transport == "i2c") {
        std::vector<uint8_t> bytes { static_cast<uint8_t>(number(w.at("reg"), args)) };
        double v = number(w.at("value"), args);
        if (w.value("_scaled", false))
            v = unscaled(v, w);
        const auto enc = encodeBytes(v, w.value("format", "u8"));
        bytes.insert(bytes.end(), enc.begin(), enc.end());
        tr.i2c(params.at("port").get<std::string>(), params.at("addr").get<uint16_t>(), bytes, 0);
    } else if (p.transport == "ble") {
        double v = number(w.at("value"), args);
        if (w.value("_scaled", false))
            v = unscaled(v, w);
        tr.bleWrite(params.at("addr").get<std::string>(), str(w, "char"), encodeBytes(v, w.value("format", "u8")));
    } else if (p.transport == "mqtt-local") {
        const std::string topic = str(w, "topic");
        std::string payload;
        if (w.contains("payload")) {
            const json pl = templated(w["payload"], args);
            payload = pl.is_string() ? pl.get<std::string>() : pl.dump();
        } else {
            payload = json(number(w.at("value"), args)).dump();
        }
        tr.mqttPublish(topic, payload);
    }
}

Values fromMqtt(const Thing &t, const Profile &p, const std::string &topic, const std::string &payload)
{
    Values out;
    for (const auto &prop : p.properties) {
        json m;
        try {
            m = substitute(prop.map, t.params);
        } catch (const std::invalid_argument &) {
            continue;
        }
        if (!m.contains("topic") || m["topic"] != topic)
            continue;
        json v;
        try {
            v = json::parse(payload);
        } catch (const json::exception &) {
            v = payload;
        }
        if (m.contains("json")) {
            // "a.b" walks objects.
            std::string path = m["json"].get<std::string>();
            std::size_t at = 0;
            while (v.is_object() && at != std::string::npos) {
                const std::size_t dot = path.find('.', at);
                const std::string key = path.substr(at, dot == std::string::npos ? dot : dot - at);
                if (!v.contains(key)) {
                    v = nullptr;
                    break;
                }
                v = json(v[key]);
                at = dot == std::string::npos ? dot : dot + 1;
            }
        }
        if (v.is_null())
            continue;
        if (prop.type == "string")
            out[prop.name] = v.is_string() ? v : json(v.dump());
        else if (v.is_number() || v.is_boolean())
            out[prop.name] = typed(prop, scaled(v.is_boolean() ? double(v.get<bool>()) : v.get<double>(), m));
        else if (v.is_string() && prop.type == "bool")
            out[prop.name] = v == "on" || v == "ON" || v == "true" || v == "1";
    }
    return out;
}

Values fromBle(const Thing &t, const Profile &p, const std::string &uuid, const std::vector<uint8_t> &value)
{
    Values out;
    for (const auto &prop : p.properties) {
        const json m = substitute(prop.map, t.params);
        if (m.contains("char") && m["char"] == uuid)
            try {
                out[prop.name] = typed(prop, scaled(decodeBytes(value, m.value("format", "u8"), m.value("byte", 0u)), m));
            } catch (const std::invalid_argument &) {
            }
    }
    return out;
}

std::vector<std::string> mqttTopics(const Thing &t, const Profile &p)
{
    std::vector<std::string> out;
    if (p.transport != "mqtt-local")
        return out;
    for (const auto &prop : p.properties) {
        const json m = substitute(prop.map, t.params);
        if (m.contains("topic") && std::find(out.begin(), out.end(), m["topic"]) == out.end())
            out.push_back(m["topic"].get<std::string>());
    }
    return out;
}

std::vector<std::string> bleNotifyChars(const Thing &t, const Profile &p)
{
    std::vector<std::string> out;
    if (p.transport != "ble")
        return out;
    for (const auto &prop : p.properties) {
        const json m = substitute(prop.map, t.params);
        if (m.contains("char") && m.value("notify", false))
            out.push_back(m["char"].get<std::string>());
    }
    return out;
}

uint64_t pollCostUs(const Thing &t, const Profile &p, unsigned baud)
{
    if (p.transport != "modbus")
        return 2000;
    // Request 8 bytes + reply 5 + 2 per register, 11 bits a byte, plus 3.5
    // characters of silence each way.
    uint64_t regs = 0;
    for (const auto &prop : p.properties) {
        std::string table;
        uint16_t addr;
        if (modbusAddress(substitute(prop.map, t.params), table, addr))
            regs += prop.map.value("words", 1u);
    }
    const uint64_t chars = 8 + 5 + 2 * regs + 7;
    return chars * 11 * 1'000'000ull / (baud ? baud : 9600);
}

} // namespace esca::iot
