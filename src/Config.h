#pragma once
#include <string>
#include <vector>
#include "json.hpp"

struct Config {
    std::string base_url, token, server_id;
    int poll_wait_s = 25, timeout_s = 10;
    bool roster_present = false;   // a `roster` key exists (reserved; unused in v1)
    bool valid = false;
};

// Parses config JSON. Required: base_url, server_id, and the credential -- `token`
// (what the agent's plugin-files op writes) with `bearer` accepted as a fallback so
// P2/stub configs keep working. All three must be non-empty strings.
// Optional: poll_wait_s, timeout_s (integers; keep defaults if absent/invalid),
// `roster` (any type; presence only, reserved for a later roster/badge feature).
// bad_keys receives the NAMES of missing/blank/invalid fields only -- never values,
// so a bad config can be logged without leaking the token.
inline Config parse_config(const std::string& json, std::vector<std::string>& bad_keys) {
    Config c;
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(json);
    } catch (...) {
        bad_keys.push_back("<parse-error>");
        return c; // valid stays false
    }
    if (!j.is_object()) {
        bad_keys.push_back("<not-an-object>");
        return c;
    }
    auto req_str = [&](const char* key, std::string& dst) -> bool {
        auto it = j.find(key);
        if (it == j.end() || !it->is_string()) { bad_keys.push_back(key); return false; }
        std::string v = it->get<std::string>();
        if (v.empty()) { bad_keys.push_back(key); return false; }
        // Reject control chars (CR/LF/etc.) -- a token with \r\n would inject HTTP headers.
        for (unsigned char ch : v) if (ch < 0x20) { bad_keys.push_back(key); return false; }
        dst = v;
        return true;
    };
    bool ok = true;
    ok &= req_str("base_url", c.base_url);
    // Credential key: `token` wins whenever the key EXISTS (any type) -- a broken token
    // must fail closed, never silently fall back to a stale `bearer` left in the file.
    // Only when no `token` key is present at all do we read `bearer` (stub/P2 compat).
    // Neither key present -> the failure is reported under the preferred name, "token".
    const char* cred_key = (j.find("token")  != j.end()) ? "token"
                         : (j.find("bearer") != j.end()) ? "bearer"
                                                         : "token";
    ok &= req_str(cred_key, c.token);
    ok &= req_str("server_id", c.server_id);
    // Reserved: presence only, never validated or logged by value in v1.
    c.roster_present = (j.find("roster") != j.end());

    // Optional ints: accept only [1,3600]. Absent -> keep default silently.
    // Present but non-integer or out-of-range -> keep default AND name the key
    // (a bad optional degrades to default; it does NOT invalidate the config).
    // Range-checked as long long so >INT_MAX values are rejected, not overflowed.
    auto opt_int = [&](const char* key, int& dst) {
        auto it = j.find(key);
        if (it == j.end()) return;
        if (it->is_number_integer()) {
            long long v = it->get<long long>();
            if (v >= 1 && v <= 3600) { dst = static_cast<int>(v); return; }
        }
        bad_keys.push_back(key);
    };
    opt_int("poll_wait_s", c.poll_wait_s);
    opt_int("timeout_s", c.timeout_s);

    c.valid = ok;
    return c;
}
