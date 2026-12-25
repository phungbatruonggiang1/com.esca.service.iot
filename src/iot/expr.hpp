// A small expression language for profiles and rules (SDD-22):
//   numbers, true/false, names ("channel", "cabin.temp"), + - * / %,
//   < <= > >= == !=, && || !, parentheses.
// Values are doubles; booleans are 0 and 1. Parsed once, evaluated often.

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>

namespace esca::iot {

class Expr {
public:
    /// Throws std::invalid_argument naming the position of a syntax error.
    static Expr parse(const std::string &text);

    /// `lookup` returns nothing for an unknown name; the result is then nothing.
    using Lookup = std::function<std::optional<double>(const std::string &)>;
    std::optional<double> eval(const Lookup &lookup) const;

    /// Every name the expression reads.
    const std::set<std::string> &names() const { return names_; }
    const std::string &text() const { return text_; }

    struct Node;

private:
    std::shared_ptr<const Node> root_;
    std::set<std::string> names_;
    std::string text_;
};

} // namespace esca::iot
