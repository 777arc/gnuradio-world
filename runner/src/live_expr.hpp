#pragma once
// Arithmetic over live controls, recalculated while the flowgraph runs.
//
// A parameter that names a QT GUI Range or a Function Probe on its own is bound
// straight to that variable. One that *computes* something from it --
// `int(probe)`, `freq/2` -- has to be evaluated again on every change, and the
// Python-subset evaluator lives in the editor (editor/src/expr.ts), not here.
//
// So the editor does everything that needs a parser. On the Run path it folds
// each part of the expression no live variable reaches down to a number and
// writes what is left in postfix, behind a prefix no parameter would carry:
//
//     int(probe) + samp_rate/1000   ->   __live__ $probe int 32 +
//
// That leaves this side a stack machine: no names but the live ones, no
// precedence, no function table beyond the operators below. The counterpart is
// editor/src/live-expr.ts, and runner/test/live_expr_cases.json is run against
// both, so an operator added to one has to be added to the other.
//
// Free of GNU Radio headers so runner/test/grc_test.cpp can compile it on the
// host.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace live_expr {

inline const std::string& prefix()
{
    static const std::string text = "__live__ ";
    return text;
}

inline bool is_program(const std::string& text)
{
    return text.compare(0, prefix().size(), prefix()) == 0;
}

// Python's rounding: half to even, and on the exact binary value for a digit
// count -- which is what printf does. A negative digit count rounds to tens.
inline double round_half_even(double value, double digits)
{
    const int places = static_cast<int>(digits);
    if (places < 0) {
        const double scale = std::pow(10.0, -places);
        return std::nearbyint(value / scale) * scale;
    }
    if (places == 0)
        return std::nearbyint(value);
    char text[400];
    const int length =
        std::snprintf(text, sizeof(text), "%.*f", std::min(places, 60), value);
    if (length <= 0 || length >= static_cast<int>(sizeof(text)))
        return value;
    return std::strtod(text, nullptr);
}

// Python's %: the result takes the divisor's sign.
inline double modulo(double a, double b)
{
    double rest = std::fmod(a, b);
    if (rest != 0.0 && (rest < 0.0) != (b < 0.0))
        rest += b;
    return rest;
}

// Python's //, by way of its own remainder: floor(a / b) rounds the quotient
// first and gives 1 // 0.1 as 10, where Python says 9.
inline double floor_divide(double a, double b)
{
    const double quotient = (a - modulo(a, b)) / b;
    const double whole = std::floor(quotient);
    return quotient - whole > 0.5 ? whole + 1.0 : whole;
}

class Program
{
public:
    // Throws on anything the editor would not have written.
    explicit Program(const std::string& text)
    {
        std::istringstream words(is_program(text) ? text.substr(prefix().size()) : text);
        std::string word;
        int depth = 0;
        while (words >> word) {
            Step step;
            if (word[0] == '$' && word.size() > 1) {
                step.kind = Step::variable;
                step.name = word.substr(1);
                d_names.insert(step.name);
                ++depth;
            } else if (auto unary = unary_operators().find(word);
                       unary != unary_operators().end()) {
                step.kind = Step::unary;
                step.apply1 = unary->second;
                if (depth < 1) throw std::runtime_error("malformed live expression");
            } else if (auto binary = binary_operators().find(word);
                       binary != binary_operators().end()) {
                step.kind = Step::binary;
                step.apply2 = binary->second;
                if (depth < 2) throw std::runtime_error("malformed live expression");
                --depth;
            } else {
                char* end = nullptr;
                step.kind = Step::number;
                step.value = std::strtod(word.c_str(), &end);
                if (end != word.c_str() + word.size())
                    throw std::runtime_error("unknown live expression operator '" + word +
                                             "'");
                ++depth;
            }
            d_steps.push_back(std::move(step));
        }
        if (depth != 1) throw std::runtime_error("malformed live expression");
    }

    // The live variables this reads, each once.
    const std::set<std::string>& names() const { return d_names; }

    // Nothing at all where Python would raise -- a division by zero, a domain
    // error -- or where a variable is missing. The caller keeps the last value.
    std::optional<double> evaluate(const std::map<std::string, double>& values) const
    {
        std::vector<double> stack;
        for (const Step& step : d_steps) {
            double result = step.value;
            if (step.kind == Step::variable) {
                auto it = values.find(step.name);
                if (it == values.end()) return std::nullopt;
                result = it->second;
            } else if (step.kind == Step::unary) {
                result = step.apply1(stack.back());
                stack.pop_back();
            } else if (step.kind == Step::binary) {
                const double right = stack.back();
                stack.pop_back();
                result = step.apply2(stack.back(), right);
                stack.pop_back();
            }
            // Checked at every step: 1/(1/x) at x = 0 raises in Python, and
            // would come out as a plausible 0 if only the end were looked at.
            if (!std::isfinite(result)) return std::nullopt;
            stack.push_back(result);
        }
        return stack.back();
    }

private:
    using Unary = double (*)(double);
    using Binary = double (*)(double, double);

    struct Step {
        enum Kind { number, variable, unary, binary } kind = number;
        double value = 0.0;
        std::string name;
        Unary apply1 = nullptr;
        Binary apply2 = nullptr;
    };

    static const std::map<std::string, Unary>& unary_operators()
    {
        static const std::map<std::string, Unary> table = {
            { "neg", [](double x) { return -x; } },
            { "int", [](double x) { return std::trunc(x); } },
            { "abs", [](double x) { return std::fabs(x); } },
            { "floor", [](double x) { return std::floor(x); } },
            { "ceil", [](double x) { return std::ceil(x); } },
            { "sqrt", [](double x) { return std::sqrt(x); } },
            { "exp", [](double x) { return std::exp(x); } },
            { "log", [](double x) { return std::log(x); } },
            { "log10", [](double x) { return std::log10(x); } },
            { "log2", [](double x) { return std::log2(x); } },
            { "sin", [](double x) { return std::sin(x); } },
            { "cos", [](double x) { return std::cos(x); } },
            { "tan", [](double x) { return std::tan(x); } },
            { "asin", [](double x) { return std::asin(x); } },
            { "acos", [](double x) { return std::acos(x); } },
            { "atan", [](double x) { return std::atan(x); } },
            { "sinh", [](double x) { return std::sinh(x); } },
            { "cosh", [](double x) { return std::cosh(x); } },
            { "tanh", [](double x) { return std::tanh(x); } },
        };
        return table;
    }

    static const std::map<std::string, Binary>& binary_operators()
    {
        static const std::map<std::string, Binary> table = {
            { "+", [](double a, double b) { return a + b; } },
            { "-", [](double a, double b) { return a - b; } },
            { "*", [](double a, double b) { return a * b; } },
            { "/", [](double a, double b) { return a / b; } },
            { "//", floor_divide },
            { "%", modulo },
            { "**", [](double a, double b) { return std::pow(a, b); } },
            { "min", [](double a, double b) { return b < a ? b : a; } },
            { "max", [](double a, double b) { return b > a ? b : a; } },
            { "atan2", [](double a, double b) { return std::atan2(a, b); } },
            { "hypot", [](double a, double b) { return std::hypot(a, b); } },
            { "round", round_half_even },
        };
        return table;
    }

    std::vector<Step> d_steps;
    std::set<std::string> d_names;
};

} // namespace live_expr
