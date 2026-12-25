#include "rules.hpp"

#include <random>
#include <stdexcept>

using nlohmann::json;

namespace esca::iot {

namespace {
std::string newId()
{
    static std::mt19937_64 rng { std::random_device {}() };
    static const char *hex = "0123456789abcdef";
    std::string s = "r-";
    for (int i = 0; i < 8; ++i)
        s += hex[rng() & 15];
    return s;
}
} // namespace

Rule ruleFrom(const json &j)
{
    Rule r;
    r.id = j.value("id", "");
    if (r.id.empty())
        r.id = newId();
    r.name = j.value("name", r.id);
    r.when = Expr::parse(j.at("when").get<std::string>());
    if (r.when.names().empty())
        throw std::invalid_argument("rule " + r.name + ": the condition reads no property");
    r.hold = std::chrono::seconds(j.value("for_s", 0));
    const json &then = j.at("then");
    r.device = then.at("device").get<std::string>();
    r.command = then.at("command").get<std::string>();
    r.args = then.value("args", json::object());
    r.enabled = j.value("enabled", true);
    return r;
}

json toJson(const Rule &r)
{
    return { { "id", r.id },
             { "name", r.name },
             { "when", r.when.text() },
             { "for_s", r.hold.count() },
             { "then", { { "device", r.device }, { "command", r.command }, { "args", r.args } } },
             { "enabled", r.enabled } };
}

void RuleEngine::set(Rule r)
{
    state_.erase(r.id);
    const std::string id = r.id;
    rules_.erase(id);
    rules_.emplace(id, std::move(r));
}

bool RuleEngine::remove(const std::string &id)
{
    state_.erase(id);
    return rules_.erase(id) > 0;
}

bool RuleEngine::enable(const std::string &id, bool on)
{
    const auto it = rules_.find(id);
    if (it == rules_.end())
        return false;
    it->second.enabled = on;
    state_.erase(id);
    return true;
}

std::optional<Firing> RuleEngine::evaluate(Rule &r, const Expr::Lookup &lookup, Clock::time_point now)
{
    if (!r.enabled)
        return std::nullopt;
    State &s = state_[r.id];
    const auto v = r.when.eval(lookup);
    const bool truth = v && *v != 0;
    if (!truth) {
        s.truth = false;
        s.since.reset();
        s.firedThisEdge = false;
        return std::nullopt;
    }
    if (!s.truth) {
        s.truth = true;
        s.since = now;
    }
    if (s.firedThisEdge || now - *s.since < r.hold)
        return std::nullopt;
    s.firedThisEdge = true;
    if (s.lastFire && now - *s.lastFire < minInterval_) {
        rateLimited_.push_back(r.id);
        r.lastResult = "rate-limited";
        return std::nullopt;
    }
    s.lastFire = now;
    return Firing { r.id, r.device, r.command, r.args };
}

std::vector<Firing> RuleEngine::changed(const std::string &name, const Expr::Lookup &lookup, Clock::time_point now)
{
    std::vector<Firing> out;
    for (auto &[id, r] : rules_)
        if (r.when.names().count(name))
            if (auto f = evaluate(r, lookup, now))
                out.push_back(*f);
    return out;
}

std::vector<Firing> RuleEngine::tick(const Expr::Lookup &lookup, Clock::time_point now)
{
    std::vector<Firing> out;
    for (auto &[id, r] : rules_)
        if (r.hold.count() > 0)
            if (auto f = evaluate(r, lookup, now))
                out.push_back(*f);
    return out;
}

std::vector<std::string> RuleEngine::takeRateLimited()
{
    std::vector<std::string> out;
    out.swap(rateLimited_);
    return out;
}

} // namespace esca::iot
