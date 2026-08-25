#pragma once
#include <string>
#include <vector>
#include "json.hpp"

struct OutboxLine {
    std::string from, text;
};

// Parses an outbox response body into lines. Tolerant: an empty body, a non-array,
// a parse error, or any malformed entry yields no line (never throws). Each kept entry
// must carry string "from" and "text".
inline std::vector<OutboxLine> parse_outbox(const std::string& json) {
    std::vector<OutboxLine> out;
    if (json.empty()) return out;
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(json);
    } catch (...) {
        return out;
    }
    if (!j.is_array()) return out;
    for (const auto& e : j) {
        if (!e.is_object()) continue;
        auto f = e.find("from");
        auto t = e.find("text");
        if (f == e.end() || t == e.end() || !f->is_string() || !t->is_string()) continue;
        out.push_back({f->get<std::string>(), t->get<std::string>()});
    }
    return out;
}
