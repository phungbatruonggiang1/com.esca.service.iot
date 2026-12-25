// Local rules (SDD-22 RuleEngine): "when <condition> [for N s] then
// <thing>.<command>(args)". The condition is an expression over
// "thing.property" names. A rule fires on the edge from false to true (after
// holding for N s when it has a duration), at most once per 10 s, and goes
// through the same command path as people.

#pragma once

#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "expr.hpp"

namespace esca::iot {

struct Rule {
    std::string id, name;
    Expr when;
    std::chrono::seconds hold { 0 };
    std::string device, command;
    nlohmann::json args = nlohmann::json::object();
    bool enabled = true;
    std::string lastResult; ///< "fired", "blocked: ...", "rate-limited"
};

/// {"id"?, "name", "when", "for_s", "then": {"device", "command", "args"}, "enabled"}
Rule ruleFrom(const nlohmann::json &j);
nlohmann::json toJson(const Rule &r);

struct Firing {
    std::string rule, device, command;
    nlohmann::json args;
};

class RuleEngine {
public:
    using Clock = std::chrono::steady_clock;

    explicit RuleEngine(std::chrono::seconds minInterval = std::chrono::seconds(10)) : minInterval_(minInterval) {}

    void set(Rule r);
    bool remove(const std::string &id);
    bool enable(const std::string &id, bool on);
    std::map<std::string, Rule> &rules() { return rules_; }

    /// Evaluates every rule that reads `name` ("thing.prop"); returns what
    /// fires now. Rules with a duration fire later from tick().
    std::vector<Firing> changed(const std::string &name, const Expr::Lookup &lookup, Clock::time_point now);
    std::vector<Firing> tick(const Expr::Lookup &lookup, Clock::time_point now);
    /// Rules that wanted to fire but were inside their 10 s window.
    std::vector<std::string> takeRateLimited();

private:
    struct State {
        bool truth = false;
        std::optional<Clock::time_point> since; ///< condition true since
        bool firedThisEdge = false;
        std::optional<Clock::time_point> lastFire;
    };
    std::optional<Firing> evaluate(Rule &r, const Expr::Lookup &lookup, Clock::time_point now);
    std::chrono::seconds minInterval_;
    std::map<std::string, Rule> rules_;
    std::map<std::string, State> state_;
    std::vector<std::string> rateLimited_;
};

} // namespace esca::iot
