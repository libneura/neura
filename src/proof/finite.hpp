#pragma once

// The complete input of this checker is a finite proposition and a map of
// operations. It knows nothing about NeuraIR, elaboration or proof tactics.
// The runner supplies checked circuit rows. The SDK can instead supply
// independently interpreted definitions.
#include "tooling/json.hpp"
#include "util/int128.hpp"

#include <algorithm>
#include <charconv>
#include <functional>
#include <limits>
#include <stdexcept>

namespace neura::proof {

using tooling::Json;
using Values = std::vector<std::string>;
using Apply = std::function<std::string(const std::string&, const Values&)>;

inline void require(bool valid, const char* message = "invalid finite proof") {
    if (!valid) throw std::runtime_error(message);
}

inline std::uint64_t step_allowance(const Json& spec, std::uint64_t outer = std::numeric_limits<std::uint64_t>::max()) {
    const auto limit = spec["limit"].integer();
    require(limit >= 0);
    return limit ? std::min(outer, static_cast<std::uint64_t>(limit)) : outer;
}

inline std::int64_t number(std::string_view s) {
    std::int64_t n;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    require(ec == std::errc{} && end == s.data() + s.size(), "expected a decimal integer");
    return n;
}

// -1 denotes a Boolean, positive sizes denote fieldless enum domains.
inline std::size_t cardinality(const Json& type) {
    const auto n = type.integer();
    require(n == -1 || (n > 0 && n <= 65536), "expected a Boolean or fieldless enum");
    return n == -1 ? 2 : static_cast<std::size_t>(n);
}

inline std::string value(const Json& type, std::size_t index) {
    require(index < cardinality(type), "value outside its domain");
    return type.integer() == -1 ? (index ? "true" : "false") : std::to_string(index);
}

inline std::size_t ordinal(const Json& type, const std::string& v) {
    if (type.integer() == -1) {
        require(v == "true" || v == "false");
        return v == "true";
    }
    auto i = static_cast<std::size_t>(number(v));
    require(i < cardinality(type));
    return i;
}

inline std::size_t rows(const Json& inputs) {
    require(inputs.is_array() && inputs.size() <= 64);
    std::size_t count = 1;
    for (const auto& type : inputs.items()) {
        const auto size = cardinality(type);
        require(count <= 65536 / size, "finite operation exceeds the row limit");
        count *= size;
    }
    return count;
}

inline Values arguments(const Json& inputs, std::size_t row) {
    Values args(inputs.size());
    for (auto i = inputs.size(); i-- > 0;) {
        const auto n = cardinality(inputs[i]);
        args[i] = value(inputs[i], row % n);
        row /= n;
    }
    return args;
}

struct Checker {
    std::size_t fuel = 1'000'000;
    unsigned depth = 0;
    Apply apply;
    bool symbolic = false;

    // Expression fuel limits the checker itself. A portable default also
    // spends its caller's block budget on entry, branch targets, calls to
    // the original image and continuations after nested calls.
    std::uint64_t remaining_steps = std::numeric_limits<std::uint64_t>::max();

    void charge(std::uint64_t cost = 1) {
        require(cost <= remaining_steps, "portable default exceeds .MaxSteps");
        remaining_steps -= cost;
    }

    std::string run_default(const Json& spec, Values& args) {
        const auto outer = remaining_steps;
        const auto start = step_allowance(spec, outer);
        remaining_steps = start;
        charge();
        auto result = evaluate(spec["default"], args);
        remaining_steps = outer - (start - remaining_steps);
        return result;
    }

    // Opaque values can be forwarded and compared by reflexivity. Distinct
    // variable names carry no evidence that their actual values differ.
    static bool opaque(const std::string& v) { return v.starts_with('\x1e'); }

    static bool truth(const std::string& s) {
        require(s == "true" || s == "false", "expected a Boolean");
        return s == "true";
    }

    // Use a wider signed intermediate for every machine width. The one
    // product that could exceed it (uint64 * uint64) is checked first.
    struct Integer {
        Int128 lo, hi;

        explicit Integer(std::string_view type) {
            if (type == "byte") type = "uint8";
            if (type == "int") type = "int32";
            const bool positive = type.starts_with("uint");
            require(positive || type.starts_with("int"), "unsupported scalar type");
            const auto bits = number(type.substr(positive ? 4 : 3));
            require(bits == 8 || bits == 16 || bits == 32 || bits == 64);
            const auto bound = Int128{1} << static_cast<unsigned>(bits - (positive ? 0 : 1));
            lo = positive ? Int128{0} : -bound;
            hi = bound - 1;
        }

        Int128 read(std::string_view s) const {
            if (lo < 0) {
                const Int128 value = number(s);
                require(lo <= value && value <= hi, "signed integer outside its domain");
                return value;
            }
            std::uint64_t value = 0;
            const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), value);
            require(error == std::errc{} && end == s.data() + s.size() && Int128{value} <= hi,
                    "unsigned integer outside its domain");
            return value;
        }

        std::string text(Int128 value) const {
            require(lo <= value && value <= hi, "integer overflow");
            return lo < 0 ? std::to_string(static_cast<std::int64_t>(value)) :
                            std::to_string(static_cast<std::uint64_t>(value));
        }

        std::string compute(std::string_view op, Int128 a, Int128 b) const {
            if (op == "+") return text(a + b);
            if (op == "-") return text(a - b);
            if (op == "*") {
                require(lo < 0 || !a || b <= hi / a, "integer overflow");
                return text(a * b);
            }
            if (op == "/" && b != 0) return text(a / b);
            if (op == "%" && b != 0) return text(a % b);
            if (op == "&") return text(a & b);
            if (op == "|") return text(a | b);
            if (op == "^") return text(a ^ b);
            if (op == "<") return a < b ? "true" : "false";
            if (op == ">") return a > b ? "true" : "false";
            if (op == "<=") return a <= b ? "true" : "false";
            if (op == ">=") return a >= b ? "true" : "false";
            throw std::runtime_error("invalid or trapping integer operation");
        }
    };

    // Variables are lexical slots. Calls start a fresh environment. Both
    // recursion through definitions and quantifier products consume fuel.
    std::string evaluate(const Json& e, Values& env) {
        require(fuel && depth < 96, "independent verification limit exceeded");
        --fuel;
        ++depth;
        struct Pop { unsigned& n; ~Pop() { --n; } } pop{depth};
        const auto op = e[0u].string();
        const auto sub = [&](std::size_t i) { return evaluate(e[i], env); };
        const auto yes = [](bool b) -> std::string { return b ? "true" : "false"; };
        if (op == "literal") {
            require(e[1].is_string() && (!symbolic || !opaque(e[1].string())));
            return e[1].string();
        }
        if (op == "var") return env.at(e[1].integer(-1));
        if (op == "arbitrary") {
            const auto index = e[1].integer(-1);
            require(symbolic && index >= 0 && index <= 1024);
            auto local = env;
            local.resize(static_cast<std::size_t>(index) + 1);
            local.back() = "\x1evar" + std::to_string(index);
            return evaluate(e[2], local);
        }
        if (op == "tuple") {
            require(symbolic);
            // Length-prefix components so nesting never re-escapes a
            // previous encoding. Bound materialization as well as depth.
            std::string tuple = "\x1etuple";
            for (std::size_t i = 1; i < e.size(); ++i) {
                auto part = sub(i);
                require(tuple.size() + part.size() <= (1u << 20), "independent tuple size limit exceeded");
                tuple += std::to_string(part.size()) + ":";
                tuple += part;
            }
            return tuple;
        }
        if (op == "then") {
            (void)sub(1);
            return sub(2);
        }
        if (op == "integer") {
            const Integer type(e[1].string());
            const auto a = type.read(sub(3));
            const auto b = type.read(sub(4));
            return type.compute(e[2].string(), a, b);
        }
        if (op == "let") {
            auto v = sub(1);
            env.push_back(std::move(v));
            auto result = sub(2);
            env.pop_back();
            return result;
        }
        if (op == "guard") {
            require(!truth(sub(1)), "reachable trap");
            charge();
            return sub(2);
        }
        if (op == "forall" || op == "exists") {
            const bool universal = op == "forall";
            const auto count = cardinality(e[1]);
            const auto index = e[2].integer(-1);
            require(index >= 0 && index <= 1024);
            auto local = env;
            local.resize(static_cast<std::size_t>(index) + 1);
            for (std::size_t i = 0; i < count; ++i) {
                local.back() = value(e[1], i);
                if (truth(evaluate(e[3], local)) != universal) return yes(!universal);
            }
            return yes(universal);
        }
        if (op == "call") {
            Values args;
            for (std::size_t i = 2; i < e.size(); ++i) args.push_back(sub(i));
            auto answer = apply(e[1].string(), std::move(args));
            charge();
            return answer;
        }
        if (op == "if") {
            const auto selected = truth(sub(1)) ? 2 : 3;
            charge();
            return sub(selected);
        }
        if (op == "!") return yes(!truth(sub(1)));
        if (op == "implies") return yes(!truth(sub(1)) || truth(sub(2)));
        if (op == "&&" || op == "||") {
            const bool all = op == "&&";
            for (std::size_t i = 1; i < e.size(); ++i) {
                const auto value = truth(sub(i));
                if (i + 1 < e.size()) charge();
                if (value != all) return yes(!all);
            }
            return yes(all);
        }
        require(op == "==" || op == "!=", "unsupported proof expression");
        const auto a = sub(1);
        const auto b = sub(2);
        if (symbolic && (opaque(a) || opaque(b)))
            require(a == b, "cannot distinguish arbitrary values by their names");
        return yes(op == "==" ? a == b : a != b);
    }

    void verify(const Json& goals) {
        require(goals.is_array());
        for (const auto& goal : goals.items()) {
            Values env;
            require(truth(evaluate(goal, env)), "independent checker found a counterexample");
        }
    }
};

} // namespace neura::proof
