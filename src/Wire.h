#pragma once
// Wire.h -- the #759 plugin-ingress dialect for QAConanChat. PURE: no Conan-Api, no
// WinHTTP, no Windows headers, so every rule here is host-tested (tests/test_qaconanchat.cpp).
//
// OUT (POST /v1/plugin/events): body {"events":[<envelope>,...]}, each envelope
//   {"schema_version":1,"kind":...,"seq":...,"captured_at":...,"payload":{...}}.
//   server_id is NEVER emitted -- the agent attributes the server from the bearer token
//   (#759 decision). ChatMessage keeps server_id for local logs only.
// IN  (GET /v1/plugin/outbox?wait=N): body {"commands":[{id,kind,...}]}.
//
// Mirrors the house pattern from asaapi-qacrossarkchat (Envelope.h / Heartbeat.h /
// Outbound.h). Strict and fail-closed by design: an agent bug must surface as a rejected
// command id, never as an unintended in-game broadcast.
#include <string>
#include <vector>
#include <cstddef>
#include "json.hpp"
#include "ChatMessage.h"

namespace wire {

inline constexpr int kSchemaVersion = 1;

// dump() with replace: chat text is arbitrary bytes off the game thread and a bare
// dump() throws on invalid UTF-8 (nlohmann type_error.316, live-proven in QCAC).
inline std::string dump_safe(const nlohmann::json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// Byte-cap a display string WITHOUT splitting a UTF-8 sequence (a half sequence would
// reach the game's FString builder as garbage). Trims back to the last lead byte.
inline void clamp_utf8(std::string& s, std::size_t max_bytes) {
    if (s.size() <= max_bytes) return;
    std::size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;  // back off continuation bytes
    s.resize(n);
}

inline std::string envelope(const char* kind, unsigned long long seq,
                            const std::string& captured_at, const nlohmann::json& payload) {
    nlohmann::json e;
    e["schema_version"] = kSchemaVersion;
    e["kind"] = kind ? kind : "";
    e["seq"] = seq;
    e["captured_at"] = captured_at;
    e["payload"] = payload;
    return dump_safe(e);
}

// Conan chat payload v1 (pinned): {name, channel, text, uid, steam_id}. steam_id is ""
// from the plugin (not in ChatRpcData); the agent enriches uid -> SteamID64, fail-open.
inline std::string chat_envelope(unsigned long long seq, const std::string& captured_at,
                                 const ChatMessage& m) {
    nlohmann::json p;
    p["name"]     = m.name;
    p["channel"]  = m.channel;
    p["text"]     = m.text;
    p["uid"]      = m.uid;
    p["steam_id"] = m.steam_id;
    return envelope("chat.message", seq, captured_at, p);
}

// One /link submission on its way to the agent (T9). uid/char_name are read from the
// invoker's ChatRpcData IN-PROCESS, so they are authoritative and unspoofable; `code` is
// the raw argument the player typed (LinkCommand.h trims it and caps it at 16 bytes --
// format validation is qabot's job, not the plugin's).
struct LinkRequest {
    std::string code, uid, char_name;
};

// link.request payload v1 (pinned): EXACTLY {code, uid, char_name}. uid is the int64
// CharacterUniqueID rendered as a decimal string (same convention as chat.message's uid),
// which is what qabot writes into platform_links(kind="conan").
inline std::string link_request_envelope(unsigned long long seq, const std::string& captured_at,
                                         const LinkRequest& r) {
    nlohmann::json p;
    p["code"]      = r.code;
    p["uid"]       = r.uid;
    p["char_name"] = r.char_name;
    return envelope("link.request", seq, captured_at, p);
}

struct Heartbeat {
    std::string plugin_build;
    unsigned long long queue_depth = 0, queue_dropped = 0, captured = 0, sent_ok = 0, sent_failed = 0;
    std::string poll_state = "idle";     // "idle" | "inflight"
};

// server.heartbeat payload. config_generation/roster_version/roster_load are emitted as
// the fixed v1 values the #759 heartbeat store expects (the plugin has no config
// generation counter and no roster yet) -- honest constants, not sampled metrics.
inline std::string heartbeat_envelope(unsigned long long seq, const std::string& captured_at,
                                      const Heartbeat& h) {
    nlohmann::json p;
    p["plugin_build"]      = h.plugin_build;
    p["config_generation"] = 0;
    p["roster_version"]    = 0;
    p["roster_load"]       = "never";
    p["queue_depth"]       = h.queue_depth;
    p["queue_dropped"]     = h.queue_dropped;
    p["captured"]          = h.captured;
    p["sent_ok"]           = h.sent_ok;
    p["sent_failed"]       = h.sent_failed;
    p["poll_state"]        = h.poll_state;
    return envelope("server.heartbeat", seq, captured_at, p);
}

// Splice pre-serialized envelopes without re-parsing (house BuildEventsBody pattern).
inline std::string events_body(const std::vector<std::string>& envelopes) {
    std::string body;
    body.reserve(envelopes.size() * 256 + 16);
    body += "{\"events\":[";
    for (std::size_t i = 0; i < envelopes.size(); ++i) {
        if (i) body += ',';
        body += envelopes[i];
    }
    body += "]}";
    return body;
}

// One outbox command. `kind` is the exact lowercase wire string; only the kinds listed in
// parse_commands are ever produced. `audience` is meaningful for chat.send ("server" only
// in v1 -- the Conan injector broadcasts to every controller and cannot target one player).
struct Command {
    std::string id, kind, audience, text, sender_name, origin_map;
    bool structured = false;
};

// Bracket-strip: '[' -> '(' and ']' -> ')'. The game wraps an injected userName in
// brackets, and the structured render splices "] [" between origin and sender, so a
// crafted name like "Fox] [ADMIN" could otherwise forge a second speaker label. Fox
// ruling 2026-08-24: strip on BOTH sides (agent-side and here).
inline void strip_brackets(std::string& s) {
    for (char& ch : s) {
        if (ch == '[') ch = '(';
        else if (ch == ']') ch = ')';
    }
}

// PINNED v1 inject render. The game renders an injected line as "[<from>]: <text>", so an
// unstructured command stays on the P2 "Discord" label and a structured one composes
// "<origin_map>] [<sender_name>" -> "[Discord] [Fox]: text" with the injector untouched.
// Lives here (not in Main.cpp) so the composition is host-tested.
inline std::string render_from(const Command& c) {
    if (!c.structured) return std::string("Discord");
    std::string name = c.sender_name, map = c.origin_map;
    strip_brackets(name);
    strip_brackets(map);
    if (map.empty()) return name;
    return map + "] [" + name;
}

// Parse an outbox body. Returns false when the BODY is unusable ({"commands":[...]} missing
// or JSON invalid) -- caller logs one diagnosable line and delivers nothing. Per-command
// failures land in `rejected` as the command id ("<no id>" when absent) -- ids only, never
// text or sender names (log hygiene: an outbox line can carry player text).
//
// Strict, no defaulting except audience-absent => "server":
//   chat.send                 non-empty string id + non-empty string text required;
//                             audience absent or "server" ok, anything else rejected.
//   config.reload / roster.reload / status.request / scheduler.daily_restart
//                             pass through as bare kind commands (v1 noop, acked in logs).
//   anything else             rejected by id.
// `structured` is KEY PRESENCE of a string sender_name (even ""), matching the house rule --
// the caller branches on the flag, not on name emptiness. An explicit "structured" field in
// the body is ignored on purpose: presence of the compose fields is the single source of truth.
inline bool parse_commands(const std::string& body, std::vector<Command>& out,
                           std::vector<std::string>& rejected) {
    out.clear();
    rejected.clear();
    const auto j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_object()
        || !j.contains("commands") || !j["commands"].is_array())
        return false;

    for (const auto& item : j["commands"]) {
        if (!item.is_object()) { rejected.push_back("<no id>"); continue; }

        std::string id;
        if (item.contains("id") && item["id"].is_string())
            id = item["id"].get<std::string>();
        const std::string rid = id.empty() ? std::string("<no id>") : id;

        if (!item.contains("kind") || !item["kind"].is_string()) { rejected.push_back(rid); continue; }
        const std::string kind = item["kind"].get<std::string>();

        Command cmd;
        cmd.id = id;
        cmd.kind = kind;

        if (kind == "config.reload" || kind == "roster.reload"
            || kind == "status.request" || kind == "scheduler.daily_restart") {
            out.push_back(std::move(cmd));
            continue;
        }
        if (kind != "chat.send") { rejected.push_back(rid); continue; }

        // chat.send: id required (rejected/undelivered logging needs it)
        if (id.empty()) { rejected.push_back(rid); continue; }

        // A target key is disqualifying ON ITS OWN, whatever the audience says: Conan v1
        // has no private delivery (the injector broadcasts to every controller), so a
        // command carrying target_eos_id must surface as a rejection, never as a
        // server-wide broadcast of something meant for one player.
        if (item.contains("target_eos_id")) { rejected.push_back(rid); continue; }

        cmd.audience = "server";
        if (item.contains("audience")) {
            if (!item["audience"].is_string() || item["audience"].get<std::string>() != "server") {
                rejected.push_back(rid);      // "player" and friends: refuse, never broadcast
                continue;
            }
        }
        if (!item.contains("text") || !item["text"].is_string()
            || item["text"].get<std::string>().empty()) {
            rejected.push_back(rid);
            continue;
        }
        cmd.text = item["text"].get<std::string>();
        // Optional compose fields (agent-supplied). Present + string kept (incl. ""),
        // wrong type ignored => legacy "Discord" render. Display byte caps 64, UTF-8 safe.
        if (item.contains("sender_name") && item["sender_name"].is_string()) {
            cmd.structured = true;
            cmd.sender_name = item["sender_name"].get<std::string>();
            clamp_utf8(cmd.sender_name, 64);
        }
        if (item.contains("origin_map") && item["origin_map"].is_string()) {
            cmd.origin_map = item["origin_map"].get<std::string>();
            clamp_utf8(cmd.origin_map, 64);
        }
        out.push_back(std::move(cmd));
    }
    return true;
}

} // namespace wire
