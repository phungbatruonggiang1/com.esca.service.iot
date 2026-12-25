// The parts of esca-bled that need no BlueZ (SDD-23): UUIDs, device paths,
// scan filters, reconnect back-off, the connection cap and the set-up line
// stream.

#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace esca::ble {

/// "2a6e", "0x2A6E" or "00002A6E-0000-1000-8000-00805F9B34FB" → lower-case 128-bit form.
/// Throws std::invalid_argument for anything else.
std::string normalizeUuid(const std::string &uuid);

/// "AA:BB:CC:DD:EE:FF" ↔ "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF".
std::string devicePath(const std::string &adapterPath, const std::string &addr);
std::optional<std::string> addrFromPath(const std::string &path);
/// The device a characteristic path belongs to ("/org/bluez/hci0/dev_X/service0010/char0011" → ".../dev_X").
std::string deviceOfPath(const std::string &path);

/// True when no filter is set, or the device advertises one of the UUIDs.
bool matchesFilter(const std::vector<std::string> &deviceUuids, const std::vector<std::string> &filter);

/// Reconnect delays 1, 2, 4 ... capped at 60 s; reset on success.
class Backoff {
public:
    using Clock = std::chrono::steady_clock;
    explicit Backoff(std::chrono::seconds first = std::chrono::seconds(1), std::chrono::seconds max = std::chrono::seconds(60))
        : first_(first), max_(max), delay_(first) {}
    bool due(Clock::time_point now) const { return now >= next_; }
    void failed(Clock::time_point now)
    {
        next_ = now + delay_;
        delay_ = std::min(delay_ * 2, max_);
    }
    void succeeded()
    {
        delay_ = first_;
        next_ = {};
    }
    std::chrono::seconds delay() const { return delay_; }

private:
    std::chrono::seconds first_, max_, delay_;
    Clock::time_point next_ {};
};

/// Bytes written by the phone → whole JSON lines. A line longer than `max`
/// is dropped with everything up to its newline.
class LineAssembler {
public:
    explicit LineAssembler(std::size_t max = 4096) : max_(max) {}
    std::vector<std::string> feed(const std::vector<uint8_t> &bytes);
    void reset()
    {
        buf_.clear();
        dropping_ = false;
    }

private:
    std::size_t max_;
    std::string buf_;
    bool dropping_ = false;
};

/// Splits a reply line into notifications of at most `mtu` bytes; the last
/// one ends with '\n'.
std::vector<std::vector<uint8_t>> chunkLine(const std::string &line, std::size_t mtu);

/// A display name for a passkey alert: "123456" with leading zeros.
std::string passkeyText(uint32_t passkey);

} // namespace esca::ble
