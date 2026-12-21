#pragma once
// Lower a parsed .grc flowgraph into the {blocks, connections} shape the runner
// consumes. This is the "generate" step GRC/the editor used to do; kept free of
// GNU Radio headers so it can be unit-tested natively (see tests).

#include <nlohmann/json.hpp>

#include <cerrno>
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace grc_lower {

using nlohmann::json;

// The live variables: the QT GUI controls, widgets that publish a value other
// blocks' numeric parameters bind to, and the Function Probe, which publishes
// one it polls from a block and has no widget. They stay live in the graph (unlike plain `variable`
// blocks, whose values are inlined away), so run_now() builds them before
// anything else and keeps them for the whole run.
//
// The id prefix is the rule, matching the scan in lower() below and `isVar` in
// editor/src/expr.ts. Some of these also carry a message port and therefore a
// gr::block, which run_now() connects as it would any other block's; Digital
// Number Control is the one whose id predates the naming convention.
inline bool is_variable_control(const std::string& id) {
    return id.rfind("variable_qtgui_", 0) == 0 ||
           id == "variable_function_probe" ||
           id == "qtgui_msgdigitalnumbercontrol";
}

// GRC's Virtual Source and Virtual Sink (grc/core/blocks/virtual.py) are
// stream-routing abstractions, not DSP blocks: a Virtual Sink collects the
// stream ids its input is wired to and a Virtual Source with the same
// `stream_id` parameter fans that stream out to its own connections. Native
// GRC resolves the pair away while generating code (grc/workflows/common.py's
// _connections(), over grc/core/ports/_virtual_connections.py), so neither
// block ever reaches the runtime -- which is why lower() drops them here and
// rewrites the wires instead of registering factories for them.
inline bool is_virtual_source_id(const std::string& id) { return id == "virtual_source"; }
inline bool is_virtual_sink_id(const std::string& id) { return id == "virtual_sink"; }
inline bool is_virtual_id(const std::string& id) {
    return is_virtual_source_id(id) || is_virtual_sink_id(id);
}

// The flowgraph's chosen scheduler, from the browser-only `scheduler` key on the
// options block. Empty means "whatever the runner's default is".
//
// Native GRC ignores an options key it does not know -- Block.import_data()
// swallows the KeyError, and the options block's insert_grc_parameters() only
// reads keys it names -- so a .grc carrying this still loads there without a
// word. It is dropped on a native re-save, which is the whole cost.
//
// Two shapes have to be accepted, exactly as the editor's loader accepts them:
// the top-level `options:` key GRC writes, and an `options` entry under
// `blocks:`, which is how a hand-written flowgraph often spells it.
inline std::string scheduler_of(const json& g) {
    auto from = [](const json& node) -> std::string {
        if (!node.is_object()) return {};
        auto params = node.find("parameters");
        if (params == node.end() || !params->is_object()) return {};
        auto it = params->find("scheduler");
        if (it == params->end() || !it->is_string()) return {};
        return it->get<std::string>();
    };
    auto opts = g.find("options");
    if (opts != g.end()) {
        std::string name = from(*opts);
        if (!name.empty()) return name;
    }
    auto blocks = g.find("blocks");
    if (blocks != g.end() && blocks->is_array())
        for (const auto& b : *blocks)
            if (b.is_object() && b.value("id", std::string()) == "options")
                return from(b);
    return {};
}

// A GRC scalar (int/string) rendered as a string, for connection port tokens.
inline std::string scalar_to_str(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number()) return std::to_string(v.get<double>());
    return v.dump();
}

// GRC stores every parameter as a string; the runner's factories expect numbers
// for numeric params (as the editor's JSON used to provide). Convert fully
// numeric strings back to numbers; leave expressions/enums/text as strings.
// Uses strtoll/strtod (non-throwing): std::stoll/std::stod on non-numeric text
// throw, and in this Emscripten build that exception escapes uncatchably.
// Parameters whose value is text even when it reads as a number, so
// coerce_numeric below must leave them alone. A device serial number is the
// case that forced this: "00000001" is not the integer 1, and coercing it loses
// the leading zeros the dongle actually reports, so the serial never matches
// again. Anything here is a parameter a *human* types or a picker fills in,
// never one a factory wants as a number.
// Ordered cheapest-first on purpose: this runs for every parameter of every
// block, and almost none of them are named one of these, so the block-id
// comparisons are never reached for the overwhelming majority of calls.
inline bool is_text_param(const std::string& block_id, const std::string& param) {
    if (param == "device")
        return block_id == "wasm_rtlsdr_source" ||
               block_id == "wasm_plutosdr_source" ||
               block_id == "wasm_plutosdr_sink" ||
               block_id == "wasm_hackrf_source" ||
               block_id == "wasm_hackrf_sink" ||
               block_id == "wasm_bb60_source" ||
               block_id == "wasm_usrp_b2xx_source" ||
               block_id == "wasm_grwire_source";
    if (param == "server" || param == "wire_format" || param == "gains")
        return block_id == "wasm_grwire_source";
    // Names, not values: with a variable called `level` in the flowgraph, a
    // Function Probe's `function_name: level` would become its number.
    if (param == "block_id" || param == "function_name")
        return block_id == "variable_function_probe";
    return false;
}

inline json coerce_numeric(const std::string& s) {
    if (s.empty()) return json(s);
    const char* b = s.c_str();
    char* end = nullptr;
    errno = 0;
    long long ll = std::strtoll(b, &end, 10);
    if (end == b + s.size() && errno == 0) {
        // Only when the integer is the *whole* meaning of the text. "007" is a
        // serial number, a call sign or a label, and std::to_string(7) is not
        // it: a factory reading the parameter as text (registry_helpers'
        // text(), which dumps a non-string) would get "7" and the leading
        // zeros would be gone for good. is_text_param below exists because a
        // device serial forced the question; this is the general answer, and it
        // costs a numeric parameter nothing -- registry_helpers' number()
        // parses a numeric string just as happily as a JSON number.
        if (std::to_string(ll) == s) return json(ll);
        return json(s);
    }
    errno = 0; end = nullptr;
    double d = std::strtod(b, &end);
    if (end == b + s.size() && end != b && errno == 0) return json(d);
    return json(s);
}

// Lower: drop the options block, `note` annotations, disabled blocks and their
// wires; inline plain `variable` values into referencing params; hop stream
// connections over bypassed blocks; keep variable controls. Connection port
// tokens in .grc are already stream indices (== GR connect port numbers), so no
// remapping here.
inline json lower(const json& g) {
    static const json empty_arr = json::array();
    const json& blocks = (g.contains("blocks") && g["blocks"].is_array()) ? g["blocks"] : empty_arr;
    const json& rawconns = (g.contains("connections") && g["connections"].is_array()) ? g["connections"] : empty_arr;

    std::map<std::string, std::string> stateOf;
    std::map<std::string, std::string> idOf;
    for (const auto& b : blocks) {
        if (!b.contains("name") || !b["name"].is_string()) continue;
        const std::string bname = b["name"].get<std::string>();
        idOf[bname] = b.value("id", std::string());
        std::string st = "enabled";
        if (b.contains("states") && b["states"].is_object()) {
            // GRC writes `state: enabled|disabled|bypassed`, but files saved by
            // older versions (several gr-satellites examples) carry the boolean
            // `state: true|false` instead.
            const auto& s = b["states"];
            auto it = s.find("state");
            if (it != s.end() && it->is_boolean())
                st = it->get<bool>() ? "enabled" : "disabled";
            else if (it != s.end() && it->is_string())
                st = it->get<std::string>();
        }
        stateOf[bname] = st;
    }
    auto enabled = [&](const std::string& n) { auto it = stateOf.find(n); return it != stateOf.end() && it->second != "disabled"; };
    auto bypassed = [&](const std::string& n) { auto it = stateOf.find(n); return it != stateOf.end() && it->second == "bypassed"; };
    auto active = [&](const std::string& n) { return enabled(n) && !bypassed(n); };

    // Plain `variable` blocks: inline their (possibly chained) numeric values.
    std::map<std::string, std::string> plainVar;
    for (const auto& b : blocks) {
        if (b.value("id", std::string()) != "variable") continue;
        const std::string name = b.value("name", std::string());
        if (name.empty() || !active(name) || !b.contains("parameters") || !b["parameters"].is_object()) continue;
        plainVar[name] = b["parameters"].value("value", std::string());
    }
    std::function<json(const std::string&, std::set<std::string>&)> resolveVar =
        [&](const std::string& name, std::set<std::string>& seen) -> json {
        auto it = plainVar.find(name);
        if (it == plainVar.end() || seen.count(name)) return json(name);
        seen.insert(name);
        const std::string raw = it->second;
        json numeric = coerce_numeric(raw);
        if (!numeric.is_string()) return numeric;       // a concrete number
        if (plainVar.count(raw)) return resolveVar(raw, seen);
        return json(raw);
    };
    auto resolveParams = [&](const std::string& block_id, const json& params) -> json {
        json r = json::object();
        if (params.is_object())
            for (auto& it : params.items()) {
                const json& v = it.value();
                if (v.is_string()) {
                    const std::string s = v.get<std::string>();
                    if (is_text_param(block_id, it.key())) r[it.key()] = s;
                    else if (plainVar.count(s)) { std::set<std::string> seen; r[it.key()] = resolveVar(s, seen); }
                    else r[it.key()] = coerce_numeric(s);
                } else r[it.key()] = v;
            }
        return r;
    };

    // Virtual Source/Sink resolution, mirroring native GRC
    // (grc/core/ports/_virtual_connections.py over grc/workflows/common.py).
    // A Virtual Sink's `stream_id` names a stream; every enabled Virtual
    // Source carrying the same id distributes whatever feeds the sink's input
    // to its own connections. Neither block reaches the runtime, so wires that
    // touch one are rewritten into direct producer->consumer connections here.
    auto virtualKind = [&](const std::string& name) -> int {
        auto it = idOf.find(name);
        if (it == idOf.end()) return 0;
        if (is_virtual_source_id(it->second)) return 1;
        if (is_virtual_sink_id(it->second)) return 2;
        return 0;
    };
    std::map<std::string, std::string> virtualSid;
    std::multimap<std::string, std::string> vksBySid;   // stream id -> sink name, active only
    for (const auto& b : blocks) {
        const std::string name = b.value("name", std::string());
        if (virtualKind(name) == 0 || name.empty()) continue;
        std::string sid;
        if (b.contains("parameters") && b["parameters"].is_object() &&
            b["parameters"].contains("stream_id"))
            sid = scalar_to_str(b["parameters"]["stream_id"]);
        virtualSid[name] = sid;
        if (virtualKind(name) == 2 && active(name)) vksBySid.emplace(sid, name);
    }
    // Stream adjacency into each block, over the *raw* connections: resolveUp
    // needs it both for the wires feeding a Virtual Sink and for hopping a
    // bypassed block's inputs, and either may itself be a virtual wire.
    std::multimap<std::string, std::pair<std::string, std::string>> inStream;
    for (const auto& c : rawconns)
        if (c.is_array() && c.size() >= 4 && c[0].is_string() && c[2].is_string())
            inStream.emplace(c[2].get<std::string>(),
                             std::make_pair(c[0].get<std::string>(), scalar_to_str(c[1])));
    // Walk from a port back to the real producer ports feeding it. A Virtual
    // Source follows its stream id to every matching Virtual Sink and on to
    // their inputs; a bypassed block contributes whatever feeds its inputs,
    // the upstream mirror of resolveDown's hop; anything disabled or unknown
    // contributes nothing. `seen` is taken by value so sibling branches do not
    // prune each other -- only a true loop (a virtual pair wired back into
    // itself) stops the walk, which native reports as a LoopError.
    std::function<std::vector<std::pair<std::string, std::string>>(
        const std::string&, const std::string&, std::set<std::string>)>
        resolveUp = [&](const std::string& name, const std::string& port,
                        std::set<std::string> seen) {
        std::vector<std::pair<std::string, std::string>> res;
        const int kind = virtualKind(name);
        if (kind == 1) {
            if (!active(name) || !seen.insert(name).second) return res;
            auto range = vksBySid.equal_range(virtualSid[name]);
            for (auto vit = range.first; vit != range.second; ++vit) {
                auto in = inStream.equal_range(vit->second);
                for (auto iit = in.first; iit != in.second; ++iit)
                    for (auto& r : resolveUp(iit->second.first, iit->second.second, seen))
                        res.push_back(r);
            }
            return res;
        }
        if (kind == 2) return res;                    // a sink has no outputs
        if (active(name)) { res.emplace_back(name, port); return res; }
        if (!bypassed(name) || !seen.insert(name).second) return res;
        auto in = inStream.equal_range(name);
        for (auto iit = in.first; iit != in.second; ++iit)
            for (auto& r : resolveUp(iit->second.first, iit->second.second, seen))
                res.push_back(r);
        return res;
    };

    // Devirtualize the stream wires: every connection that touches a virtual
    // block becomes the direct connections native GRC would have generated.
    // A wire into a Virtual Sink is the stream's upstream end and is dropped;
    // a wire out of a Virtual Source is replaced by one wire per resolved
    // producer. A wire between two virtual blocks resolves to nothing, as it
    // does natively.
    struct StreamConn { std::string src, dst, sp, dp; };
    std::vector<StreamConn> eff;
    for (const auto& c : rawconns) {
        if (!(c.is_array() && c.size() >= 4 && c[0].is_string() && c[2].is_string()))
            continue;
        const std::string src = c[0].get<std::string>();
        const std::string dst = c[2].get<std::string>();
        const std::string sp = scalar_to_str(c[1]);
        const std::string dp = scalar_to_str(c[3]);
        if (virtualKind(src) == 1) {
            if (virtualKind(dst)) continue;
            for (const auto& r : resolveUp(src, sp, {}))
                eff.push_back({ r.first, dst, r.second, dp });
        } else if (virtualKind(src) || virtualKind(dst)) {
            continue;
        } else {
            eff.push_back({ src, dst, sp, dp });
        }
    }

    // Stream adjacency for bypass hopping, over the devirtualized wires.
    std::multimap<std::string, std::pair<std::string, std::string>> outStream;
    for (const auto& e : eff)
        outStream.emplace(e.src, std::make_pair(e.dst, e.dp));
    std::function<std::vector<std::pair<std::string, std::string>>(const std::string&, const std::string&, std::set<std::string>&)>
        resolveDown = [&](const std::string& name, const std::string& port, std::set<std::string>& seen) {
            std::vector<std::pair<std::string, std::string>> res;
            if (active(name)) { res.push_back({ name, port }); return res; }
            if (!bypassed(name) || seen.count(name)) return res;
            seen.insert(name);
            auto range = outStream.equal_range(name);
            for (auto it = range.first; it != range.second; ++it) {
                auto sub = resolveDown(it->second.first, it->second.second, seen);
                res.insert(res.end(), sub.begin(), sub.end());
            }
            return res;
        };

    json connsOut = json::array();
    std::set<std::string> emitted;
    for (const auto& e : eff) {
        if (!active(e.src)) continue;
        std::set<std::string> seen;
        for (auto& d : resolveDown(e.dst, e.dp, seen)) {
            const std::string key = e.src + "|" + e.sp + ">" + d.first + "|" + d.second;
            if (!emitted.insert(key).second) continue;
            json conn = json::array();
            conn.push_back(e.src);
            conn.push_back(static_cast<int>(std::strtol(e.sp.c_str(), nullptr, 10)));
            conn.push_back(d.first);
            conn.push_back(static_cast<int>(std::strtol(d.second.c_str(), nullptr, 10)));
            connsOut.push_back(std::move(conn));
        }
    }
    for (const auto& c : rawconns) {
        if (c.is_object()) {                       // message connection
            const std::string src = c.value("src_blk_id", std::string());
            const std::string dst = c.value("snk_blk_id", std::string());
            // Virtual blocks have stream ports only; a message wire naming one
            // is malformed, and emitting it would dangle at byname.at() in the
            // runner. Native GRC cannot produce one either.
            if (virtualKind(src) || virtualKind(dst)) continue;
            if (!active(src) || !active(dst)) continue;
            json conn = json::array();
            conn.push_back(src); conn.push_back(c.value("src_port_id", std::string()));
            conn.push_back(dst); conn.push_back(c.value("snk_port_id", std::string()));
            conn.push_back("message");
            connsOut.push_back(std::move(conn));
        }
    }

    json blocksOut = json::array();
    for (const auto& b : blocks) {
        const std::string id = b.value("id", std::string()), name = b.value("name", std::string());
        // `note` is a canvas annotation (GRC's comment block) and
        // `wasm_challenge` states a challenge's success criteria: both carry
        // text for the editor only and have no GNU Radio block behind them, so
        // neither ever reaches the factory registry. The virtual blocks are the
        // same story one level down -- they are stream-routing sugar whose
        // wires lower() already rewrote into direct connections above.
        if (id == "options" || id == "variable" || id == "note" ||
            id == "wasm_challenge" || is_virtual_id(id) || !active(name)) continue;
        json nb = json::object();
        nb["name"] = name; nb["id"] = id;
        nb["params"] = (b.contains("parameters") && b["parameters"].is_object())
            ? resolveParams(id, b["parameters"]) : json::object();
        blocksOut.push_back(std::move(nb));
    }

    // The flowgraph's variables, by name. Every *parameter* above already has the
    // plain ones inlined, so nothing in the block registry needs this; the
    // Embedded Python Block does, because its parameter expressions are evaluated
    // by Python rather than by the editor, and `samp_rate/2` is only meaningful
    // with samp_rate in scope. See runner.cpp's Python prepare step.
    //
    // The live controls (QT GUI Range and friends) are here too, at their initial
    // value, and deliberately *not* in plainVar: inlining them into every block's
    // parameters would erase the very names run_now() matches to wire a control's
    // setter to a parameter. A Python Block's parameter set to a Range's ID gets
    // both -- Python evaluates the name to the starting value, and the Range then
    // drives the block's callback exactly as it drives a C++ block's setter.
    json variables = json::object();
    for (const auto& [name, raw] : plainVar) {
        std::set<std::string> seen;
        variables[name] = resolveVar(name, seen);
    }
    for (const auto& b : blocks) {
        const std::string id = b.value("id", std::string());
        if (!is_variable_control(id)) continue;
        const std::string name = b.value("name", std::string());
        if (name.empty() || !active(name) || !b.contains("parameters")) continue;
        const json value = coerce_numeric(b["parameters"].value("value", std::string()));
        if (!value.is_string()) variables[name] = value;
    }

    json out = json::object();
    out["blocks"] = std::move(blocksOut);
    out["connections"] = std::move(connsOut);
    out["variables"] = std::move(variables);
    // The options block is dropped above like every other non-DSP block; this
    // one key of it survives, because the runner picks its scheduler from it.
    out["scheduler"] = scheduler_of(g);
    return out;
}

} // namespace grc_lower
