#pragma once

// A parser for Python *literals* -- dicts, lists, tuples, strings, numbers,
// True/False/None -- for the parameters GRC hands straight to Python and this
// runner has to read as data. QT GUI Graphic Overlay's `overlayList` is the
// case that needed it: `[{'filename': ..., 'x': 10, 'y': 0}, ...]`, which
// upstream passes through pmt.to_pmt().
//
// Deliberately GNU-Radio-free, like grc_yaml.hpp and grc_lower.hpp, so
// runner/test/grc_test.cpp can exercise it with a plain host compiler. The
// conversion of the resulting tree to a PMT lives beside the other parameter
// readers, in registry_helpers.hpp (`py_literal_pmt()`).
//
// Only literals: a name or an expression is an error by position. The editor's
// Run path has already replaced every variable reference and expression with
// its value (resolvePyLiteral() in editor/src/py-literal.ts), so a name that
// still reaches this parser is one the editor could not evaluate.

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <vector>

namespace py_literal {

struct Value {
    enum Kind { None, Bool, Int, Float, Str, List, Tuple, Dict };
    Kind kind = None;
    bool boolean = false;
    long long integer = 0;
    double real = 0.0;
    std::string text;
    // List/Tuple elements, or a Dict's values in source order...
    std::vector<Value> items;
    // ...and, for a Dict only, the key paired with each of them.
    std::vector<Value> keys;
};

namespace detail {

class Parser {
public:
    explicit Parser(const std::string& source) : s(source) {}

    Value parse_document()
    {
        skip();
        if (i >= s.size())
            fail("is empty");
        Value first = value();
        skip();
        // A bare top-level `a, b` is a tuple in Python, exactly as `(a, b)`.
        if (i < s.size() && s[i] == ',') {
            Value tuple;
            tuple.kind = Value::Tuple;
            tuple.items.push_back(std::move(first));
            while (i < s.size() && s[i] == ',') {
                ++i;
                skip();
                if (i >= s.size())
                    break;
                tuple.items.push_back(value());
                skip();
            }
            first = std::move(tuple);
        }
        if (i < s.size())
            fail(std::string("has unexpected '") + s[i] + "'");
        return first;
    }

private:
    const std::string& s;
    std::size_t i = 0;

    [[noreturn]] void fail(const std::string& what) const
    {
        throw std::runtime_error("Python literal " + what + " at character " +
                                 std::to_string(i + 1) + ": " + s);
    }

    void skip()
    {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])))
            ++i;
    }

    Value value()
    {
        skip();
        if (i >= s.size())
            fail("ends early");
        const char c = s[i];
        if (c == '{')
            return dict();
        if (c == '[')
            return sequence(']', Value::List);
        if (c == '(')
            return sequence(')', Value::Tuple);
        if (c == '\'' || c == '"')
            return string();
        if (c == '-' || c == '+' || c == '.' || std::isdigit(static_cast<unsigned char>(c)))
            return number();
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_')
            return name();
        fail(std::string("has unexpected '") + c + "'");
    }

    Value dict()
    {
        Value out;
        out.kind = Value::Dict;
        ++i;  // {
        skip();
        while (i < s.size() && s[i] != '}') {
            Value key = value();
            skip();
            if (i >= s.size() || s[i] != ':')
                fail("expects ':' after a dict key");
            ++i;
            Value item = value();
            // A repeated key keeps its first position and its last value, as a
            // Python dict display does.
            bool replaced = false;
            for (std::size_t k = 0; k < out.keys.size(); ++k)
                if (same_key(out.keys[k], key)) {
                    out.items[k] = std::move(item);
                    replaced = true;
                    break;
                }
            if (!replaced) {
                out.keys.push_back(std::move(key));
                out.items.push_back(std::move(item));
            }
            skip();
            if (i < s.size() && s[i] == ',') {
                ++i;
                skip();
            } else if (i >= s.size() || s[i] != '}') {
                fail("expects ',' or '}' in a dict");
            }
        }
        if (i >= s.size())
            fail("has an unclosed '{'");
        ++i;  // }
        return out;
    }

    Value sequence(char close, Value::Kind kind)
    {
        Value out;
        out.kind = kind;
        ++i;  // [ or (
        skip();
        bool trailing_comma = false;
        while (i < s.size() && s[i] != close) {
            out.items.push_back(value());
            skip();
            trailing_comma = false;
            if (i < s.size() && s[i] == ',') {
                ++i;
                skip();
                trailing_comma = true;
            } else if (i >= s.size() || s[i] != close) {
                fail(std::string("expects ',' or '") + close + "'");
            }
        }
        if (i >= s.size())
            fail(std::string("has an unclosed '") + (close == ']' ? '[' : '(') + "'");
        ++i;
        // `(x)` is x; only `(x,)` is a one-element tuple.
        if (kind == Value::Tuple && out.items.size() == 1 && !trailing_comma)
            return std::move(out.items.front());
        return out;
    }

    Value string()
    {
        Value out;
        out.kind = Value::Str;
        // Adjacent literals concatenate: 'a' "b" is 'ab'.
        while (i < s.size() && (s[i] == '\'' || s[i] == '"')) {
            const char quote = s[i++];
            while (true) {
                if (i >= s.size())
                    fail("has an unterminated string");
                const char c = s[i++];
                if (c == quote)
                    break;
                if (c != '\\') {
                    out.text += c;
                    continue;
                }
                if (i >= s.size())
                    fail("has an unterminated string");
                const char e = s[i++];
                switch (e) {
                case 'n': out.text += '\n'; break;
                case 't': out.text += '\t'; break;
                case 'r': out.text += '\r'; break;
                case '0': out.text += '\0'; break;
                case '\\': case '\'': case '"': out.text += e; break;
                default: out.text += '\\'; out.text += e; break;  // as Python keeps it
                }
            }
            skip();
        }
        return out;
    }

    Value number()
    {
        const std::size_t start = i;
        if (s[i] == '+' || s[i] == '-')
            ++i;
        bool real = false;
        while (i < s.size()) {
            const char c = s[i];
            if (std::isdigit(static_cast<unsigned char>(c)) || c == '_') {
                ++i;
            } else if (c == '.') {
                real = true;
                ++i;
            } else if ((c == 'e' || c == 'E') && i > start) {
                real = true;
                ++i;
                if (i < s.size() && (s[i] == '+' || s[i] == '-'))
                    ++i;
            } else {
                break;
            }
        }
        std::string digits;
        for (std::size_t k = start; k < i; ++k)
            if (s[k] != '_')
                digits += s[k];
        if (digits.empty() || digits == "+" || digits == "-")
            fail("has a malformed number");
        Value out;
        char* end = nullptr;
        errno = 0;
        if (!real) {
            out.kind = Value::Int;
            out.integer = std::strtoll(digits.c_str(), &end, 10);
        } else {
            out.kind = Value::Float;
            out.real = std::strtod(digits.c_str(), &end);
        }
        if (!end || *end != '\0' || errno == ERANGE)
            fail("has a malformed number '" + digits + "'");
        return out;
    }

    Value name()
    {
        const std::size_t start = i;
        while (i < s.size() &&
               (std::isalnum(static_cast<unsigned char>(s[i])) || s[i] == '_'))
            ++i;
        const std::string word = s.substr(start, i - start);
        Value out;
        if (word == "True" || word == "False") {
            out.kind = Value::Bool;
            out.boolean = word == "True";
            return out;
        }
        if (word == "None")
            return out;
        i = start;
        fail("names '" + word + "', which is not a literal (the editor resolves "
             "variables on the Run path; this one could not be)");
    }

    static bool same_key(const Value& a, const Value& b)
    {
        if (a.kind != b.kind)
            return false;
        switch (a.kind) {
        case Value::None: return true;
        case Value::Bool: return a.boolean == b.boolean;
        case Value::Int: return a.integer == b.integer;
        case Value::Float: return a.real == b.real;
        case Value::Str: return a.text == b.text;
        default: return false;
        }
    }
};

} // namespace detail

// Throws std::runtime_error naming the position on anything that is not a
// literal.
inline Value parse(const std::string& source)
{
    return detail::Parser(source).parse_document();
}

// A dict's value by string key, or nullptr.
inline const Value* dict_get(const Value& dict, const std::string& key)
{
    if (dict.kind != Value::Dict)
        return nullptr;
    for (std::size_t k = 0; k < dict.keys.size(); ++k)
        if (dict.keys[k].kind == Value::Str && dict.keys[k].text == key)
            return &dict.items[k];
    return nullptr;
}

} // namespace py_literal
