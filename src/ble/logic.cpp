#include "logic.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <stdexcept>

namespace esca::ble {

std::string normalizeUuid(const std::string &in)
{
    std::string u;
    for (char c : in)
        u += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (u.rfind("0x", 0) == 0)
        u = u.substr(2);
    auto hex = [](const std::string &s) {
        return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)); });
    };
    if ((u.size() == 4 || u.size() == 8) && hex(u))
        return std::string(8 - u.size(), '0') + u + "-0000-1000-8000-00805f9b34fb";
    if (u.size() == 36 && u[8] == '-' && u[13] == '-' && u[18] == '-' && u[23] == '-' &&
        hex(u.substr(0, 8) + u.substr(9, 4) + u.substr(14, 4) + u.substr(19, 4) + u.substr(24)))
        return u;
    throw std::invalid_argument("not a UUID: " + in);
}

std::string devicePath(const std::string &adapterPath, const std::string &addr)
{
    if (addr.size() != 17)
        throw std::invalid_argument("not a Bluetooth address: " + addr);
    std::string a;
    for (std::size_t i = 0; i < addr.size(); ++i) {
        const char c = addr[i];
        if (i % 3 == 2) {
            if (c != ':')
                throw std::invalid_argument("not a Bluetooth address: " + addr);
            a += '_';
        } else {
            if (!std::isxdigit(static_cast<unsigned char>(c)))
                throw std::invalid_argument("not a Bluetooth address: " + addr);
            a += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
    }
    return adapterPath + "/dev_" + a;
}

std::optional<std::string> addrFromPath(const std::string &path)
{
    const auto at = path.find("/dev_");
    if (at == std::string::npos || path.size() < at + 5 + 17)
        return std::nullopt;
    std::string a = path.substr(at + 5, 17);
    std::replace(a.begin(), a.end(), '_', ':');
    return a;
}

std::string deviceOfPath(const std::string &path)
{
    const auto at = path.find("/dev_");
    if (at == std::string::npos)
        return {};
    const auto end = path.find('/', at + 1);
    return end == std::string::npos ? path : path.substr(0, end);
}

bool matchesFilter(const std::vector<std::string> &deviceUuids, const std::vector<std::string> &filter)
{
    if (filter.empty())
        return true;
    for (const auto &f : filter)
        for (const auto &d : deviceUuids)
            try {
                if (normalizeUuid(d) == normalizeUuid(f))
                    return true;
            } catch (const std::invalid_argument &) {
            }
    return false;
}

std::vector<std::string> LineAssembler::feed(const std::vector<uint8_t> &bytes)
{
    std::vector<std::string> out;
    for (uint8_t b : bytes) {
        if (b == '\n') {
            if (!dropping_ && !buf_.empty()) {
                if (!buf_.empty() && buf_.back() == '\r')
                    buf_.pop_back();
                out.push_back(buf_);
            }
            buf_.clear();
            dropping_ = false;
            continue;
        }
        if (dropping_)
            continue;
        buf_ += static_cast<char>(b);
        if (buf_.size() > max_) {
            buf_.clear();
            dropping_ = true;
        }
    }
    return out;
}

std::vector<std::vector<uint8_t>> chunkLine(const std::string &line, std::size_t mtu)
{
    const std::string s = line + "\n";
    if (mtu == 0)
        mtu = 20;
    std::vector<std::vector<uint8_t>> out;
    for (std::size_t at = 0; at < s.size(); at += mtu)
        out.emplace_back(s.begin() + static_cast<long>(at), s.begin() + static_cast<long>(std::min(s.size(), at + mtu)));
    return out;
}

std::string passkeyText(uint32_t passkey)
{
    char b[16];
    std::snprintf(b, sizeof b, "%06u", passkey % 1000000);
    return b;
}

} // namespace esca::ble
