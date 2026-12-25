#include "scheduler.hpp"

#include <algorithm>

namespace esca::iot {

void PollScheduler::add(const std::string &id, const std::string &port, std::chrono::milliseconds period, uint64_t costUs,
                        Clock::time_point now)
{
    Entry e;
    e.id = id;
    e.port = port;
    e.period = std::max(period, std::chrono::milliseconds(50));
    e.costUs = costUs;
    e.next = now;
    entries_[id] = e;
}

void PollScheduler::remove(const std::string &id)
{
    entries_.erase(id);
}

double PollScheduler::stretch(const std::string &port) const
{
    // Load = Σ cost / period over the things on the port that are polled.
    double load = 0;
    for (const auto &[id, e] : entries_)
        if (e.port == port && !e.offline)
            load += double(e.costUs) / (double(e.period.count()) * 1000.0);
    return load > maxBusy_ ? load / maxBusy_ : 1.0;
}

std::chrono::milliseconds PollScheduler::effectivePeriod(const Entry &e) const
{
    if (e.offline)
        return std::chrono::duration_cast<std::chrono::milliseconds>(retry_);
    return std::chrono::milliseconds(static_cast<int64_t>(double(e.period.count()) * stretch(e.port) + 0.5));
}

std::vector<std::string> PollScheduler::due(Clock::time_point now)
{
    // Most overdue first, one per port.
    std::vector<Entry *> ready;
    for (auto &[id, e] : entries_)
        if (e.next <= now && !busy_[e.port])
            ready.push_back(&e);
    std::sort(ready.begin(), ready.end(), [](const Entry *a, const Entry *b) { return a->next < b->next; });
    std::vector<std::string> out;
    for (Entry *e : ready)
        if (!busy_[e->port]) {
            busy_[e->port] = true;
            out.push_back(e->id);
        }
    return out;
}

std::optional<PollScheduler::Clock::time_point> PollScheduler::nextDue() const
{
    std::optional<Clock::time_point> n;
    for (const auto &[id, e] : entries_)
        if (!n || e.next < *n)
            n = e.next;
    return n;
}

std::optional<bool> PollScheduler::done(const std::string &id, bool ok, Clock::time_point now)
{
    const auto it = entries_.find(id);
    if (it == entries_.end())
        return std::nullopt;
    Entry &e = it->second;
    busy_[e.port] = false;
    const bool was = e.offline;
    if (ok) {
        e.misses = 0;
        e.offline = false;
    } else if (++e.misses >= 3) {
        e.offline = true;
    }
    e.next = now + effectivePeriod(e);
    if (e.offline != was)
        return e.offline;
    return std::nullopt;
}

const PollScheduler::Entry *PollScheduler::entry(const std::string &id) const
{
    const auto it = entries_.find(id);
    return it == entries_.end() ? nullptr : &it->second;
}

} // namespace esca::iot
