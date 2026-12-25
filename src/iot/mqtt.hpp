// A small MQTT 3.1.1 client for field devices on the local broker (SDD-22
// TC03): CONNECT, SUBSCRIBE, PUBLISH at QoS 0 out and QoS 0/1 in, PINGREQ.
// Written out like the Modbus master so the frames are tested byte for byte
// and no library is needed. One thread owns the socket and reconnects with
// back-off; messages are handed to a callback on that thread.

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace esca::iot::mqtt {

std::vector<uint8_t> connectPacket(const std::string &clientId, uint16_t keepAliveS,
                                   const std::string &user = {}, const std::string &password = {});
std::vector<uint8_t> subscribePacket(uint16_t packetId, const std::vector<std::string> &topics);
std::vector<uint8_t> publishPacket(const std::string &topic, const std::string &payload, bool retain = false);
std::vector<uint8_t> pingPacket();

struct Packet {
    uint8_t type = 0; ///< high nibble of the first byte: 2 CONNACK, 3 PUBLISH, 9 SUBACK, 13 PINGRESP
    uint8_t flags = 0;
    std::vector<uint8_t> body;
};

/// Takes whole packets off the front of `buf`; leaves a partial one there.
/// Throws std::runtime_error on a malformed length.
std::vector<Packet> takePackets(std::vector<uint8_t> &buf);

/// Topic, payload and (QoS 1) packet id of a PUBLISH.
bool parsePublish(const Packet &p, std::string &topic, std::string &payload, uint16_t &packetId);

/// MQTT topic filter match with + and #.
bool topicMatches(const std::string &filter, const std::string &topic);

class Client {
public:
    using OnMessage = std::function<void(const std::string &topic, const std::string &payload)>;
    using OnState = std::function<void(bool connected, const std::string &reason)>;

    Client(std::string host, uint16_t port, std::string clientId, OnMessage onMessage, OnState onState = {});
    ~Client();

    void subscribe(const std::string &topic);
    /// False when not connected; QoS 0, nothing is queued.
    bool publish(const std::string &topic, const std::string &payload, bool retain = false);
    bool connected() const { return connected_; }

private:
    void run();
    bool sendAll(const std::vector<uint8_t> &b);
    std::string host_;
    uint16_t port_;
    std::string clientId_;
    OnMessage onMessage_;
    OnState onState_;
    std::mutex m_;
    std::set<std::string> topics_;
    int fd_ = -1;
    int wake_[2] = { -1, -1 };
    std::atomic<bool> stop_ { false }, connected_ { false };
    std::thread thread_;
};

} // namespace esca::iot::mqtt
