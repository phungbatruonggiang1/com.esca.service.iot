// Adapters (SDD-22): profile mappings turned into transport calls. The
// transports themselves are behind Transport so the mapping logic is tested
// without a bus; in the service it is esca-busd, esca-bled and the local
// MQTT broker.

#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "expr.hpp"
#include "profile.hpp"

namespace esca::iot {

struct Transport {
    virtual ~Transport() = default;
    virtual std::vector<uint16_t> modbusRead(const std::string &port, uint8_t unit, const std::string &table,
                                             uint16_t addr, uint16_t count) = 0;
    virtual void modbusWrite(const std::string &port, uint8_t unit, const std::string &table, uint16_t addr,
                             const std::vector<uint16_t> &values) = 0;
    virtual bool gpioGet(const std::string &line) = 0;
    virtual void gpioSet(const std::string &line, bool value) = 0;
    virtual std::vector<uint8_t> i2c(const std::string &port, uint16_t addr, const std::vector<uint8_t> &write,
                                     uint32_t readLen) = 0;
    virtual std::vector<uint8_t> bleRead(const std::string &addr, const std::string &uuid) = 0;
    virtual void bleWrite(const std::string &addr, const std::string &uuid, const std::vector<uint8_t> &value) = 0;
    virtual void mqttPublish(const std::string &topic, const std::string &payload) = 0;
};

using Values = std::map<std::string, nlohmann::json>;

/// A value of the property's type from a number.
nlohmann::json typed(const Property &p, double v);

/// Reads every polled property of the thing. Modbus registers next to each
/// other are read in one request. Throws when the device does not answer.
Values pollThing(const Thing &t, const Profile &p, Transport &tr);

/// One entry of a command's "write" list. Numbers in it may be expressions
/// over the command's arguments ("channel - 1").
void runWrite(const Thing &t, const Profile &p, const nlohmann::json &write, const Expr::Lookup &args, Transport &tr);

/// Values carried by an MQTT message on `topic`, or by a BLE notification.
Values fromMqtt(const Thing &t, const Profile &p, const std::string &topic, const std::string &payload);
Values fromBle(const Thing &t, const Profile &p, const std::string &uuid, const std::vector<uint8_t> &value);

/// Topics to subscribe and characteristics to watch for this thing.
std::vector<std::string> mqttTopics(const Thing &t, const Profile &p);
std::vector<std::string> bleNotifyChars(const Thing &t, const Profile &p);

/// Estimated bus time of one poll in microseconds (for the scheduler's
/// 70 % budget): Modbus at the port's baud, others a fixed cost.
uint64_t pollCostUs(const Thing &t, const Profile &p, unsigned baud);

} // namespace esca::iot
