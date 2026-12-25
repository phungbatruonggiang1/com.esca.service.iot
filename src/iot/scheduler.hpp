// Poll planning (SDD-22 PollScheduler): one plan per port; a port is kept at
// most 70 % busy by stretching every period on it by the same factor; a
// thing that misses 3 polls in a row is offline and retried every 30 s
// without delaying the others on the same port.

#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace esca::iot {

class PollScheduler {
public:
    using Clock = std::chrono::steady_clock;

    struct Entry {
        std::string id, port;
        std::chrono::milliseconds period { 1000 };
        uint64_t costUs = 0;
        Clock::time_point next {};
        unsigned misses = 0;
        bool offline = false;
    };

    explicit PollScheduler(double maxBusy = 0.7, std::chrono::seconds retry = std::chrono::seconds(30))
        : maxBusy_(maxBusy), retry_(retry) {}

    void add(const std::string &id, const std::string &port, std::chrono::milliseconds period, uint64_t costUs,
             Clock::time_point now);
    void remove(const std::string &id);

    /// Things due at `now`, at most one per port (a port does one thing at a time).
    std::vector<std::string> due(Clock::time_point now);
    /// When the next poll is due, if anything is planned.
    std::optional<Clock::time_point> nextDue() const;

    /// Outcome of a poll. Returns the new offline state when it changed.
    std::optional<bool> done(const std::string &id, bool ok, Clock::time_point now);

    /// Factor applied to the periods on `port` (1 when within budget).
    double stretch(const std::string &port) const;
    const Entry *entry(const std::string &id) const;

private:
    std::chrono::milliseconds effectivePeriod(const Entry &e) const;
    double maxBusy_;
    std::chrono::seconds retry_;
    std::map<std::string, Entry> entries_;
    std::map<std::string, bool> busy_; ///< port → a poll is running
};

} // namespace esca::iot
