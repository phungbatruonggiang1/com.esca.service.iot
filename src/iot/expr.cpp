#include "expr.hpp"

#include <cctype>
#include <cmath>
#include <stdexcept>
#include <vector>

namespace esca::iot {

struct Expr::Node {
    enum class Kind { Number, Name, Unary, Binary } kind;
    double number = 0;
    std::string name; // identifier, or operator
    std::shared_ptr<const Node> a, b;
};

namespace {

using NodeP = std::shared_ptr<const Expr::Node>;

class Parser {
public:
    Parser(const std::string &t, std::set<std::string> &names) : t_(t), names_(names) {}

    NodeP parse()
    {
        NodeP n = orExpr();
        skip();
        if (p_ != t_.size())
            fail("unexpected text");
        return n;
    }

private:
    [[noreturn]] void fail(const std::string &what)
    {
        throw std::invalid_argument("expression \"" + t_ + "\": " + what + " at " + std::to_string(p_));
    }
    void skip()
    {
        while (p_ < t_.size() && std::isspace(static_cast<unsigned char>(t_[p_])))
            ++p_;
    }
    bool eat(const char *op)
    {
        skip();
        const std::size_t n = std::char_traits<char>::length(op);
        if (t_.compare(p_, n, op) != 0)
            return false;
        // "<" must not swallow the start of "<=", "!" not of "!=".
        if (n == 1 && p_ + 1 < t_.size() && t_[p_ + 1] == '=' && (op[0] == '<' || op[0] == '>' || op[0] == '!' || op[0] == '='))
            return false;
        p_ += n;
        return true;
    }
    static NodeP bin(const char *op, NodeP a, NodeP b)
    {
        auto n = std::make_shared<Expr::Node>();
        n->kind = Expr::Node::Kind::Binary;
        n->name = op;
        n->a = std::move(a);
        n->b = std::move(b);
        return n;
    }
    NodeP orExpr()
    {
        NodeP n = andExpr();
        while (eat("||"))
            n = bin("||", n, andExpr());
        return n;
    }
    NodeP andExpr()
    {
        NodeP n = cmp();
        while (eat("&&"))
            n = bin("&&", n, cmp());
        return n;
    }
    NodeP cmp()
    {
        NodeP n = sum();
        for (const char *op : { "<=", ">=", "==", "!=", "<", ">" })
            if (eat(op))
                return bin(op, n, sum());
        return n;
    }
    NodeP sum()
    {
        NodeP n = product();
        for (;;) {
            if (eat("+"))
                n = bin("+", n, product());
            else if (eat("-"))
                n = bin("-", n, product());
            else
                return n;
        }
    }
    NodeP product()
    {
        NodeP n = unary();
        for (;;) {
            if (eat("*"))
                n = bin("*", n, unary());
            else if (eat("/"))
                n = bin("/", n, unary());
            else if (eat("%"))
                n = bin("%", n, unary());
            else
                return n;
        }
    }
    NodeP unary()
    {
        for (const char *op : { "!", "-" })
            if (eat(op)) {
                auto n = std::make_shared<Expr::Node>();
                n->kind = Expr::Node::Kind::Unary;
                n->name = op;
                n->a = unary();
                return n;
            }
        return atom();
    }
    NodeP atom()
    {
        skip();
        if (eat("(")) {
            NodeP n = orExpr();
            if (!eat(")"))
                fail("missing )");
            return n;
        }
        if (p_ >= t_.size())
            fail("value expected");
        auto n = std::make_shared<Expr::Node>();
        const char c = t_[p_];
        if (std::isdigit(static_cast<unsigned char>(c)) || c == '.') {
            std::size_t used = 0;
            n->kind = Expr::Node::Kind::Number;
            n->number = std::stod(t_.substr(p_), &used);
            p_ += used;
            return n;
        }
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            const std::size_t s = p_;
            auto idChar = [&](std::size_t i) {
                const unsigned char ch = static_cast<unsigned char>(t_[i]);
                if (std::isalnum(ch) || ch == '_' || ch == '.')
                    return true;
                // '-' joins a name only before a letter: "relay-a.ch1" is a
                // name, "channel-1" is a subtraction.
                return ch == '-' && i + 1 < t_.size() && std::isalpha(static_cast<unsigned char>(t_[i + 1]));
            };
            while (p_ < t_.size() && idChar(p_))
                ++p_;
            std::string id = t_.substr(s, p_ - s);
            if (id == "true" || id == "false") {
                n->kind = Expr::Node::Kind::Number;
                n->number = id == "true";
                return n;
            }
            n->kind = Expr::Node::Kind::Name;
            n->name = id;
            names_.insert(id);
            return n;
        }
        fail("value expected");
    }

    const std::string &t_;
    std::set<std::string> &names_;
    std::size_t p_ = 0;
};

std::optional<double> evalNode(const Expr::Node &n, const Expr::Lookup &lookup)
{
    using K = Expr::Node::Kind;
    switch (n.kind) {
    case K::Number:
        return n.number;
    case K::Name:
        return lookup(n.name);
    case K::Unary: {
        const auto a = evalNode(*n.a, lookup);
        if (!a)
            return std::nullopt;
        return n.name == "!" ? double(*a == 0) : -*a;
    }
    case K::Binary: {
        const auto a = evalNode(*n.a, lookup);
        if (n.name == "&&" && a && *a == 0)
            return 0.0;
        if (n.name == "||" && a && *a != 0)
            return 1.0;
        const auto b = evalNode(*n.b, lookup);
        if (!a || !b)
            return std::nullopt;
        const double x = *a, y = *b;
        const std::string &op = n.name;
        if (op == "+") return x + y;
        if (op == "-") return x - y;
        if (op == "*") return x * y;
        if (op == "/") return y == 0 ? std::nullopt : std::optional<double>(x / y);
        if (op == "%") return y == 0 ? std::nullopt : std::optional<double>(std::fmod(x, y));
        if (op == "<") return double(x < y);
        if (op == "<=") return double(x <= y);
        if (op == ">") return double(x > y);
        if (op == ">=") return double(x >= y);
        if (op == "==") return double(x == y);
        if (op == "!=") return double(x != y);
        if (op == "&&") return double(x != 0 && y != 0);
        if (op == "||") return double(x != 0 || y != 0);
    }
    }
    return std::nullopt;
}

} // namespace

Expr Expr::parse(const std::string &text)
{
    Expr e;
    e.text_ = text;
    Parser p(e.text_, e.names_);
    e.root_ = p.parse();
    return e;
}

std::optional<double> Expr::eval(const Lookup &lookup) const
{
    return root_ ? evalNode(*root_, lookup) : std::nullopt;
}

} // namespace esca::iot
