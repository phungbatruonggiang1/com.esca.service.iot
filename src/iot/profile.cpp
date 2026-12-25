#include "profile.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace fs = std::filesystem;
using nlohmann::json;

namespace esca::iot {

const Property *Profile::property(const std::string &n) const
{
    for (const auto &p : properties)
        if (p.name == n)
            return &p;
    return nullptr;
}

const Command *Profile::command(const std::string &n) const
{
    for (const auto &c : commands)
        if (c.name == n)
            return &c;
    return nullptr;
}

Profile parseProfile(const json &j)
{
    Profile p;
    p.name = j.at("profile").get<std::string>();
    p.transport = j.at("transport").get<std::string>();
    static const std::vector<std::string> transports { "modbus", "ble", "gpio", "i2c", "mqtt-local" };
    if (std::find(transports.begin(), transports.end(), p.transport) == transports.end())
        throw std::invalid_argument("profile " + p.name + ": unknown transport " + p.transport);
    p.label = j.value("label", p.name);
    p.pollMs = j.value("poll_ms", 0u);
    for (const auto &e : j.value("properties", json::array())) {
        Property prop;
        prop.name = e.at("name").get<std::string>();
        prop.type = e.value("type", "float");
        if (prop.type != "bool" && prop.type != "int" && prop.type != "float" && prop.type != "string")
            throw std::invalid_argument("profile " + p.name + ": property " + prop.name + " has type " + prop.type);
        prop.writable = e.value("access", "r") == "rw";
        prop.unit = e.value("unit", "");
        prop.map = e;
        for (const char *k : { "name", "type", "access", "unit" })
            prop.map.erase(k);
        p.properties.push_back(prop);
    }
    for (const auto &e : j.value("commands", json::array())) {
        Command c;
        c.name = e.at("name").get<std::string>();
        const json args = e.value("args", json::object());
        for (const auto &[k, v] : args.items())
            c.args[k] = v.get<std::string>();
        const json w = e.value("write", json::array());
        if (w.is_object())
            c.writes.push_back(w);
        else
            for (const auto &x : w)
                c.writes.push_back(x);
        p.commands.push_back(c);
    }
    if (j.contains("guard")) {
        p.guardClass = j["guard"].value("class", "actuator");
        p.confirm = j["guard"].value("confirm", false);
    }
    return p;
}

std::map<std::string, Profile> loadProfiles(const std::vector<std::string> &dirs)
{
    std::map<std::string, Profile> out;
    for (const auto &d : dirs) {
        std::error_code ec;
        std::vector<fs::path> files;
        for (const auto &e : fs::directory_iterator(d, ec))
            if (e.path().extension() == ".json")
                files.push_back(e.path());
        std::sort(files.begin(), files.end());
        for (const auto &f : files) {
            std::ifstream in(f);
            Profile p = parseProfile(json::parse(in));
            out[p.name] = std::move(p);
        }
    }
    return out;
}

Thing thingFrom(const json &j)
{
    Thing t;
    t.id = j.at("id").get<std::string>();
    t.name = j.value("name", t.id);
    t.profile = j.at("profile").get<std::string>();
    t.params = j.value("params", json::object());
    t.enabled = j.value("enabled", true);
    return t;
}

json toJson(const Thing &t)
{
    return { { "id", t.id }, { "name", t.name }, { "profile", t.profile }, { "params", t.params }, { "enabled", t.enabled } };
}

json substitute(const json &j, const json &params)
{
    if (j.is_string()) {
        std::string s = j.get<std::string>();
        std::size_t at = 0;
        bool whole = false;
        json single;
        while ((at = s.find("${", at)) != std::string::npos) {
            const std::size_t end = s.find('}', at);
            if (end == std::string::npos)
                break;
            const std::string key = s.substr(at + 2, end - at - 2);
            if (!params.contains(key))
                throw std::invalid_argument("parameter " + key + " is not set");
            const json &v = params[key];
            if (at == 0 && end == s.size() - 1) { // "${unit}" keeps the parameter's type
                whole = true;
                single = v;
                break;
            }
            const std::string text = v.is_string() ? v.get<std::string>() : v.dump();
            s.replace(at, end - at + 1, text);
            at += text.size();
        }
        return whole ? single : json(s);
    }
    if (j.is_object()) {
        json out = json::object();
        for (const auto &[k, v] : j.items())
            out[k] = substitute(v, params);
        return out;
    }
    if (j.is_array()) {
        json out = json::array();
        for (const auto &v : j)
            out.push_back(substitute(v, params));
        return out;
    }
    return j;
}

std::size_t formatSize(const std::string &f)
{
    if (f == "u8" || f == "s8")
        return 1;
    if (f == "u16le" || f == "s16le" || f == "u16be" || f == "s16be")
        return 2;
    if (f == "u32le" || f == "s32le" || f == "u32be" || f == "s32be" || f == "f32le" || f == "f32be")
        return 4;
    throw std::invalid_argument("unknown format " + f);
}

double decodeBytes(const std::vector<uint8_t> &b, const std::string &f, std::size_t offset)
{
    const std::size_t n = formatSize(f);
    if (b.size() < offset + n)
        throw std::invalid_argument("value too short for " + f);
    const bool be = f.size() > 2 && f.substr(f.size() - 2) == "be";
    uint32_t u = 0;
    for (std::size_t i = 0; i < n; ++i)
        u |= uint32_t(b[offset + (be ? n - 1 - i : i)]) << (8 * i);
    if (f[0] == 'f') {
        float x;
        std::memcpy(&x, &u, 4);
        return x;
    }
    if (f[0] == 's') {
        const unsigned bits = unsigned(n * 8);
        if (bits < 32 && (u >> (bits - 1) & 1))
            u |= ~uint32_t(0) << bits;
        return double(int32_t(u));
    }
    return double(u);
}

std::vector<uint8_t> encodeBytes(double v, const std::string &f)
{
    const std::size_t n = formatSize(f);
    const bool be = f.size() > 2 && f.substr(f.size() - 2) == "be";
    uint32_t u;
    if (f[0] == 'f') {
        const float x = static_cast<float>(v);
        std::memcpy(&u, &x, 4);
    } else if (f[0] == 's') {
        u = static_cast<uint32_t>(static_cast<int32_t>(std::lround(v)));
    } else {
        u = static_cast<uint32_t>(std::llround(v));
    }
    std::vector<uint8_t> out(n);
    for (std::size_t i = 0; i < n; ++i)
        out[be ? n - 1 - i : i] = uint8_t(u >> (8 * i));
    return out;
}

double decodeWords(const std::vector<uint16_t> &w, std::size_t at, unsigned words, bool isSigned, const std::string &order)
{
    if (words != 1 && words != 2)
        throw std::invalid_argument("a value is 1 or 2 registers");
    if (w.size() < at + words)
        throw std::invalid_argument("too few registers");
    if (words == 1)
        return isSigned ? double(int16_t(w[at])) : double(w[at]);
    const uint32_t hi = order == "little" ? w[at + 1] : w[at];
    const uint32_t lo = order == "little" ? w[at] : w[at + 1];
    const uint32_t u = hi << 16 | lo;
    return isSigned ? double(int32_t(u)) : double(u);
}

std::vector<uint16_t> encodeWords(double v, unsigned words, const std::string &order)
{
    const uint32_t u = static_cast<uint32_t>(static_cast<int64_t>(std::llround(v)));
    if (words == 1)
        return { uint16_t(u) };
    const uint16_t hi = uint16_t(u >> 16), lo = uint16_t(u);
    return order == "little" ? std::vector<uint16_t> { lo, hi } : std::vector<uint16_t> { hi, lo };
}

double scaled(double raw, const json &map)
{
    return raw * map.value("scale", 1.0) + map.value("offset", 0.0);
}

double unscaled(double value, const json &map)
{
    const double s = map.value("scale", 1.0);
    return (value - map.value("offset", 0.0)) / (s == 0 ? 1 : s);
}

} // namespace esca::iot
