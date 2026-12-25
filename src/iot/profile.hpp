// Profiles and things (SDD-22). A profile says everything device-specific:
// which transport, which properties with their mapping, which commands and
// how each one writes. A thing is a profile plus its parameters (port, unit,
// address, topic...). Strings in a mapping may say "${param}" to take a
// thing parameter.

#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace esca::iot {

struct Property {
    std::string name;
    std::string type = "float"; ///< bool, int, float, string
    bool writable = false;
    std::string unit;
    nlohmann::json map; ///< the transport mapping: every other key of the entry
};

struct Command {
    std::string name;
    std::map<std::string, std::string> args; ///< name → type
    std::vector<nlohmann::json> writes;      ///< "write" is one object or a list
};

struct Profile {
    std::string name, transport, label;
    unsigned pollMs = 0; ///< 0: not polled (pushed by the transport)
    std::vector<Property> properties;
    std::vector<Command> commands;
    std::string guardClass = "actuator";
    bool confirm = false;

    const Property *property(const std::string &n) const;
    const Command *command(const std::string &n) const;
};

Profile parseProfile(const nlohmann::json &j); ///< throws std::invalid_argument
/// *.json in each directory; later directories replace same-named profiles.
std::map<std::string, Profile> loadProfiles(const std::vector<std::string> &dirs);

struct Thing {
    std::string id, name, profile;
    nlohmann::json params = nlohmann::json::object(); ///< port, unit, addr, topic, ...
    bool enabled = true;
};

Thing thingFrom(const nlohmann::json &j);
nlohmann::json toJson(const Thing &t);

/// Replaces "${key}" in every string of `j` with the thing parameter.
/// Throws std::invalid_argument for a parameter the thing does not have.
nlohmann::json substitute(const nlohmann::json &j, const nlohmann::json &params);

/// Bytes ↔ numbers for BLE characteristics and I2C registers.
/// Formats: u8 s8 u16le s16le u16be s16be u32le s32le u32be s32be f32le f32be.
double decodeBytes(const std::vector<uint8_t> &b, const std::string &format, std::size_t offset = 0);
std::vector<uint8_t> encodeBytes(double v, const std::string &format);
std::size_t formatSize(const std::string &format);

/// Modbus registers (16-bit words) → number: 1 or 2 words, signed or not,
/// "big" (high word first, the usual) or "little" word order.
double decodeWords(const std::vector<uint16_t> &w, std::size_t at, unsigned words, bool isSigned,
                   const std::string &order);
std::vector<uint16_t> encodeWords(double v, unsigned words, const std::string &order);

/// Physical value from a raw one with the mapping's scale and offset, and back.
double scaled(double raw, const nlohmann::json &map);
double unscaled(double value, const nlohmann::json &map);

} // namespace esca::iot
