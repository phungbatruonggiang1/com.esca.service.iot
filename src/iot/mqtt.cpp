#include "mqtt.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

namespace esca::iot::mqtt {

namespace {

void putLength(std::vector<uint8_t> &out, std::size_t n)
{
    do {
        uint8_t b = n % 128;
        n /= 128;
        if (n)
            b |= 0x80;
        out.push_back(b);
    } while (n);
}

void putString(std::vector<uint8_t> &out, const std::string &s)
{
    out.push_back(uint8_t(s.size() >> 8));
    out.push_back(uint8_t(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

std::vector<uint8_t> frame(uint8_t first, const std::vector<uint8_t> &body)
{
    std::vector<uint8_t> out { first };
    putLength(out, body.size());
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

} // namespace

std::vector<uint8_t> connectPacket(const std::string &clientId, uint16_t keepAliveS, const std::string &user,
                                   const std::string &password)
{
    std::vector<uint8_t> b;
    putString(b, "MQTT");
    b.push_back(4); // 3.1.1
    uint8_t flags = 0x02; // clean session
    if (!user.empty())
        flags |= 0x80;
    if (!password.empty())
        flags |= 0x40;
    b.push_back(flags);
    b.push_back(uint8_t(keepAliveS >> 8));
    b.push_back(uint8_t(keepAliveS));
    putString(b, clientId);
    if (!user.empty())
        putString(b, user);
    if (!password.empty())
        putString(b, password);
    return frame(0x10, b);
}

std::vector<uint8_t> subscribePacket(uint16_t packetId, const std::vector<std::string> &topics)
{
    std::vector<uint8_t> b { uint8_t(packetId >> 8), uint8_t(packetId) };
    for (const auto &t : topics) {
        putString(b, t);
        b.push_back(1); // QoS 1 at most
    }
    return frame(0x82, b);
}

std::vector<uint8_t> publishPacket(const std::string &topic, const std::string &payload, bool retain)
{
    std::vector<uint8_t> b;
    putString(b, topic);
    b.insert(b.end(), payload.begin(), payload.end());
    return frame(uint8_t(0x30 | (retain ? 1 : 0)), b);
}

std::vector<uint8_t> pingPacket()
{
    return { 0xC0, 0x00 };
}

std::vector<Packet> takePackets(std::vector<uint8_t> &buf)
{
    std::vector<Packet> out;
    std::size_t at = 0;
    for (;;) {
        if (buf.size() - at < 2)
            break;
        std::size_t len = 0, mul = 1, i = at + 1;
        bool complete = false;
        for (int k = 0; k < 4 && i < buf.size(); ++k, ++i) {
            len += (buf[i] & 0x7F) * mul;
            mul *= 128;
            if (!(buf[i] & 0x80)) {
                complete = true;
                ++i;
                break;
            }
            if (k == 3)
                throw std::runtime_error("malformed MQTT length");
        }
        if (!complete || buf.size() - i < len)
            break;
        Packet p;
        p.type = buf[at] >> 4;
        p.flags = buf[at] & 0x0F;
        p.body.assign(buf.begin() + static_cast<long>(i), buf.begin() + static_cast<long>(i + len));
        out.push_back(std::move(p));
        at = i + len;
    }
    buf.erase(buf.begin(), buf.begin() + static_cast<long>(at));
    return out;
}

bool parsePublish(const Packet &p, std::string &topic, std::string &payload, uint16_t &packetId)
{
    if (p.type != 3 || p.body.size() < 2)
        return false;
    const std::size_t tl = std::size_t(p.body[0]) << 8 | p.body[1];
    std::size_t at = 2 + tl;
    if (p.body.size() < at)
        return false;
    topic.assign(p.body.begin() + 2, p.body.begin() + static_cast<long>(at));
    packetId = 0;
    if ((p.flags >> 1) & 3) {
        if (p.body.size() < at + 2)
            return false;
        packetId = uint16_t(p.body[at] << 8 | p.body[at + 1]);
        at += 2;
    }
    payload.assign(p.body.begin() + static_cast<long>(at), p.body.end());
    return true;
}

bool topicMatches(const std::string &filter, const std::string &topic)
{
    std::size_t f = 0, t = 0;
    while (f < filter.size()) {
        const std::size_t fe = filter.find('/', f);
        const std::string fl = filter.substr(f, fe == std::string::npos ? std::string::npos : fe - f);
        if (fl == "#")
            return true;
        if (t > topic.size())
            return false;
        const std::size_t te = topic.find('/', t);
        const std::string tl = topic.substr(t, te == std::string::npos ? std::string::npos : te - t);
        if (fl != "+" && fl != tl)
            return false;
        if ((fe == std::string::npos) != (te == std::string::npos))
            return false;
        if (fe == std::string::npos)
            return true;
        f = fe + 1;
        t = te + 1;
    }
    return false;
}

Client::Client(std::string host, uint16_t port, std::string clientId, OnMessage onMessage, OnState onState)
    : host_(std::move(host)), port_(port), clientId_(std::move(clientId)), onMessage_(std::move(onMessage)),
      onState_(std::move(onState))
{
    if (pipe2(wake_, O_CLOEXEC | O_NONBLOCK) < 0)
        throw std::runtime_error("pipe");
    thread_ = std::thread([this] { run(); });
}

Client::~Client()
{
    stop_ = true;
    (void)!::write(wake_[1], "x", 1);
    thread_.join();
    ::close(wake_[0]);
    ::close(wake_[1]);
}

void Client::subscribe(const std::string &topic)
{
    std::lock_guard<std::mutex> l(m_);
    if (!topics_.insert(topic).second)
        return;
    if (fd_ >= 0 && connected_) {
        const auto p = subscribePacket(2, { topic });
        (void)!::send(fd_, p.data(), p.size(), MSG_NOSIGNAL);
    }
}

bool Client::publish(const std::string &topic, const std::string &payload, bool retain)
{
    std::lock_guard<std::mutex> l(m_);
    if (fd_ < 0 || !connected_)
        return false;
    const auto p = publishPacket(topic, payload, retain);
    return ::send(fd_, p.data(), p.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(p.size());
}

bool Client::sendAll(const std::vector<uint8_t> &b)
{
    std::lock_guard<std::mutex> l(m_);
    return fd_ >= 0 && ::send(fd_, b.data(), b.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(b.size());
}

void Client::run()
{
    using namespace std::chrono;
    int backoff = 1;
    const uint16_t keepAlive = 30;
    while (!stop_) {
        // Connect.
        addrinfo hints {}, *res = nullptr;
        hints.ai_socktype = SOCK_STREAM;
        int fd = -1;
        if (getaddrinfo(host_.c_str(), std::to_string(port_).c_str(), &hints, &res) == 0) {
            for (addrinfo *a = res; a && fd < 0; a = a->ai_next) {
                fd = ::socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
                if (fd >= 0 && ::connect(fd, a->ai_addr, a->ai_addrlen) < 0) {
                    ::close(fd);
                    fd = -1;
                }
            }
            freeaddrinfo(res);
        }
        std::string reason = "cannot reach " + host_ + ":" + std::to_string(port_);
        if (fd >= 0) {
            {
                std::lock_guard<std::mutex> l(m_);
                fd_ = fd;
            }
            std::vector<uint8_t> buf;
            sendAll(connectPacket(clientId_, keepAlive));
            auto lastSend = steady_clock::now();
            bool ok = true;
            while (ok && !stop_) {
                pollfd p[2] = { { fd, POLLIN, 0 }, { wake_[0], POLLIN, 0 } };
                const int r = ::poll(p, 2, 1000);
                if (r < 0 && errno != EINTR)
                    break;
                if (p[1].revents) {
                    char x[16];
                    (void)!::read(wake_[0], x, sizeof x);
                }
                if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                    uint8_t tmp[4096];
                    const ssize_t n = ::recv(fd, tmp, sizeof tmp, 0);
                    if (n <= 0) {
                        reason = "broker closed the connection";
                        break;
                    }
                    buf.insert(buf.end(), tmp, tmp + n);
                    try {
                        for (const auto &pk : takePackets(buf)) {
                            if (pk.type == 2) { // CONNACK
                                if (pk.body.size() < 2 || pk.body[1] != 0) {
                                    reason = "broker refused the connection";
                                    ok = false;
                                    break;
                                }
                                std::vector<std::string> topics;
                                {
                                    std::lock_guard<std::mutex> l(m_);
                                    topics.assign(topics_.begin(), topics_.end());
                                }
                                connected_ = true;
                                backoff = 1;
                                if (!topics.empty())
                                    sendAll(subscribePacket(1, topics));
                                if (onState_)
                                    onState_(true, "");
                            } else if (pk.type == 3) {
                                std::string topic, payload;
                                uint16_t id;
                                if (parsePublish(pk, topic, payload, id)) {
                                    if (id)
                                        sendAll({ 0x40, 0x02, uint8_t(id >> 8), uint8_t(id) });
                                    onMessage_(topic, payload);
                                }
                            }
                        }
                    } catch (const std::exception &e) {
                        reason = e.what();
                        break;
                    }
                }
                if (steady_clock::now() - lastSend > seconds(keepAlive / 2)) {
                    ok = sendAll(pingPacket());
                    lastSend = steady_clock::now();
                }
            }
            {
                std::lock_guard<std::mutex> l(m_);
                fd_ = -1;
            }
            ::close(fd);
            if (connected_.exchange(false) && onState_)
                onState_(false, reason);
        }
        // Back off 1, 2, 4 ... 30 s, woken early by stop.
        pollfd p { wake_[0], POLLIN, 0 };
        ::poll(&p, 1, backoff * 1000);
        backoff = std::min(backoff * 2, 30);
    }
}

} // namespace esca::iot::mqtt
