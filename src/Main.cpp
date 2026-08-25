// QAConanChat — Conan-Api plugin glue. This is the ONLY file that touches the Conan-Api
// table. Chat OUT: hook ServerSendChatMessage, read the ChatRpcData on the game thread
// (zero I/O), enqueue, and a worker thread POSTs typed envelopes to the agent's
// /v1/plugin/events over WinHTTP (off the game thread). Chat IN: a poller long-polls
// /v1/plugin/outbox for {"commands":[...]}; a repeating game-thread task injects each
// chat.send via ClientReceiveChatMessage.
//
// P3 speaks the shipped #759 plugin-ingress dialect (see src/Wire.h): the bearer token
// attributes the server, so server_id never rides the wire; a server.heartbeat envelope
// goes out every 60 worker ticks alongside the chat events.
//
// T9 adds the link command: a "/link <code>" or "!link <code>" line is a COMMAND — both
// prefixes behave identically (the game client may filter unknown "/" text before the server
// ever sees it, so "!link" is the belt-and-braces alias) — intercepted at the hook,
// never queued to the relay, swallowed from game chat (CONAN_CANCELAR), rate-limited to one
// per uid per 5s, carried to the agent as a link.request envelope on the SAME batch POST,
// and answered privately on the invoker's OWN controller (targeted inject, never a broadcast).
// The answer is QUEUED by the hook and injected by the game-thread task a tick later: the
// hook itself never calls a game function, because it has been measured entering off-thread.
//
// THE GAME'S CHAT PATH IS SACRED: for ordinary talk AoFalar ALWAYS returns CONAN_CONTINUAR,
// on every path including exceptions — a plugin fault never swallows a player's message.
// The ONE exception (T9) is a "/link ..." (or "!link ...") line: a COMMAND, not talk. It is swallowed
// (CONAN_CANCELAR, the SDK's documented command idiom) so the code never reaches Discord,
// other games, or local chat, and it is answered privately on the invoker's own controller.
#include "Conan/ConanPluginApi.h"
#include <windows.h>
#include <atomic>
#include <thread>
#include <string>
#include <vector>
#include <chrono>
#include <fstream>
#include <sstream>
#include <ctime>
#include <cstring>
#include <cstdint>
#include "ChatMessage.h"
#include "BoundedQueue.h"
#include "Config.h"
#include "Outbox.h"
#include "Wire.h"
#include "LinkCommand.h"
#include "Transport.h"

// Build stamp reported in every heartbeat (never a secret; safe to log).
#define QCC_BUILD "p3-t9-2026-08-25"

static const char* const kEventsPath = "/v1/plugin/events";
static const char* const kOutboxPath = "/v1/plugin/outbox?wait=";
static const unsigned long kHeartbeatTicks = 60;   // worker ticks are 1s

// ---- ChatRpcData (128-byte ServerSendChatMessage param block) layout ----
// 0x000 uint64 timestamp | 0x008..0x038 UniqueNetIdRepl (non-POD, inner ptrs freed with the
// original param block) | 0x038 int64 CharacterUniqueID | 0x040 int64 targetUniqueId |
// 0x048/0x058/0x068 FString userName/Channel/Message | 0x078 bool generated.
static const uint32_t CHAT_UNIQUEID  = 0x008;   // start of UniqueNetIdRepl (wipe before inject)
static const uint32_t CHAT_UID_I64   = 0x038;   // int64 CharacterUniqueID (NOT a string)
static const uint32_t CHAT_TARGET_I64= 0x040;   // int64 targetUniqueId
static const uint32_t CHAT_NAME      = 0x048;   // userName FString
static const uint32_t CHAT_CHANNEL   = 0x058;   // channel  FString
static const uint32_t CHAT_TEXT      = 0x068;   // Message  FString

static const ConanApiTabela*     g_api = nullptr;   // loader table; outlives us, never nulled
static Config                    g_cfg;
static BoundedQueue<ChatMessage> g_out(500);        // bounded drop-oldest (chat OUT)
static BoundedQueue<OutboxLine>  g_in(200);         // bounded drop-oldest (chat IN)
// /link submissions ride the SAME POST as the chat batch but sit in their own small queue,
// so a chat flood can never push a player's link code out of the relay (and vice versa).
static BoundedQueue<wire::LinkRequest> g_links(50);
// One link.request per uid per 5s. Reached from the chat hook, which the loader's own
// thread-election notes measure entering OFF the game thread ~0.1% of the time — so the
// limiter is LOCKED (see LinkCommand.h). The monotonic clock comes in from GetTickCount64.
static link::RateLimiter          g_link_rl(5000);

// A /link answer waiting for the game thread. The hook NEVER calls a game function itself
// (review M1: a game call on the rare off-thread hook entry is crash-grade); it queues the
// answer here and the repeating inject task — which the loader guarantees runs on the game
// thread — delivers it a tick later, exactly like an inbound outbox line.
//
// `ctrl` is the invoker's controller, and it is NOT trusted as a pointer: the inject task
// only uses it if it is STILL in the live FindObjects("ConanPlayerController") list, so a
// controller destroyed between the command and the tick is skipped, never called. Reply
// text carries no code (only "submitted"/"slow down"/usage), so even the theoretical
// GC address-reuse case can misdeliver nothing secret.
struct ReplyLine {
    void*       ctrl = nullptr;
    int64_t     uid  = 0;        // logging only
    std::string text;
};
static BoundedQueue<ReplyLine>    g_replies(100);      // bounded drop-oldest
static std::atomic<bool>         g_running{false};
static std::thread*              g_worker = nullptr; // heap-held so a non-clean unload leaks
static std::thread*              g_poller = nullptr; // (harmless) instead of terminate()
static uint32_t                  g_hook_id = 0;
static uint32_t                  g_inj_task_id = 0;
static std::atomic<HINTERNET>    g_req_worker{nullptr};  // in-flight POST handle (for abort)
static std::atomic<HINTERNET>    g_req_poller{nullptr};  // in-flight long-poll handle
static unsigned char             g_template[128];   // cached ChatRpcData POD scaffold (game thread)
static std::atomic<bool>         g_capturing{false};
static std::atomic<bool>         g_have_template{false};
// Wire state: one monotonic envelope sequence shared by chat + heartbeat, plus the
// counters the heartbeat reports. All atomics — the hook (game thread), worker and
// poller touch them concurrently and none of them may ever block the game thread.
static std::atomic<unsigned long long> g_seq{0};
static std::atomic<unsigned long long> g_captured{0};
static std::atomic<unsigned long long> g_sent_ok{0};
static std::atomic<unsigned long long> g_sent_failed{0};
static std::atomic<bool>               g_poll_inflight{false};

static std::string truncate_preview(const std::string& s, size_t n = 120) {
    return s.size() <= n ? s : s.substr(0, n) + "...";
}

// UTC timestamp for captured_at, "2026-08-24T20:00:00Z". Called only from the worker
// thread (gmtime's buffer is per-thread on the Windows CRT); "" if the CRT refuses.
static std::string iso_now() {
    std::time_t t = std::time(nullptr);
    std::tm* tm = std::gmtime(&t);
    if (!tm) return std::string();
    char buf[32];
    if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", tm) == 0) return std::string();
    return std::string(buf);
}

// The PINNED v1 inject render lives in wire::render_from (host-tested): the game wraps
// the injected userName in brackets and appends ": ", so P2's plain "Discord" renders
// "[Discord]: text" and a structured Discord human renders "[Discord] [Fox]: text" with
// the injector untouched. Brackets inside agent-supplied names are neutralised there so a
// crafted name cannot forge a second speaker label.

// Read a game FString at base+offset into a std::string ("" on failure).
static std::string read_fs(const void* base, uint32_t off) {
    char buf[4096];
    buf[0] = '\0';
    if (g_api && g_api->LerTextoDoJogo(base, off, buf, (int)sizeof(buf)))
        return std::string(buf);
    return std::string();
}

// ---- /link replies (T9) ----------------------------------------------------------------
// The game renders an injected line as "[<userName>]: <text>", so these are injected with
// userName "Discord" and arrive as "[Discord]: <text>". ASCII only: the injector hands the
// text to CriarTextoDoJogo verbatim and the plugin has no UTF-16 path yet.
static const char* const kLinkAck   = "Link code submitted - watch Discord for confirmation.";
static const char* const kLinkSlow  = "Slow down - try again in a few seconds.";
static const char* const kLinkUsage = "Usage: /link <code> (or !link <code>) - get a code with /link in Discord.";
static const char* const kLinkBad   = "That code is too long - check the code Discord gave you.";
static const char* const kLinkNoId  = "Could not identify your character - relog and try again.";

// Inject ONE chat line into ONE controller. `tmpl` is a 128-byte ChatRpcData POD scaffold
// (the cached template).
//
// FRESH FStrings PER CALL, never shared: ProcessEvent frees the FString Data pointers of
// the parameter block on return, so reusing one set across controllers would double-free.
// The non-POD UniqueNetIdRepl is wiped and both int64 ids are zeroed (anonymous sender, no
// target) exactly as the broadcast injector has always done. GAME THREAD ONLY.
static bool inject_one(void* ctrl, const std::string& from, const std::string& text,
                       const unsigned char* tmpl) {
    if (!g_api || !ctrl || !tmpl) return false;
    unsigned char chat[128];
    std::memcpy(chat, tmpl, sizeof(chat));
    std::memset(chat + CHAT_UNIQUEID, 0, CHAT_UID_I64 - CHAT_UNIQUEID);  // non-POD: wipe
    int64_t zero = 0;
    std::memcpy(chat + CHAT_UID_I64,    &zero, sizeof(zero));   // anonymous sender (int64)
    std::memcpy(chat + CHAT_TARGET_I64, &zero, sizeof(zero));   // no target id
    unsigned char nameFs[16], chanFs[16], msgFs[16];
    if (!g_api->CriarTextoDoJogo(from.c_str(),  nameFs)) return false;
    if (!g_api->CriarTextoDoJogo("Global",      chanFs)) return false;   // relay -> Global only
    if (!g_api->CriarTextoDoJogo(text.c_str(),  msgFs))  return false;
    std::memcpy(chat + CHAT_NAME,    nameFs, 16);
    std::memcpy(chat + CHAT_CHANNEL, chanFs, 16);
    std::memcpy(chat + CHAT_TEXT,    msgFs,  16);
    const void*    a[1] = { chat };
    const uint32_t z[1] = { 128 };
    return g_api->ChamarFuncao(ctrl, "ClientReceiveChatMessage", a, z, 1, nullptr, 0) != 0;
}

// Handle a "/link ..." / "!link ..." line: rate-limit, queue the link.request, and queue the
// answer for the INVOKER ONLY. Runs inside the chat hook, where `ctrl` (c->Obj) IS the
// invoker's controller — no scan, no id matching. NOTHING here calls a game function
// (review M1): the answer is handed to the game-thread inject task, which re-validates the
// controller against the live object list before touching it.
//
// uid 0 (review L3) means the sender is not an identified character — a system/plugin
// broadcast that happens to start with "!link". The line is STILL swallowed (a code must
// never reach the relay, whatever the sender looks like), but no link.request is emitted and
// no rate-limit slot is consumed; the queued answer is dropped harmlessly if `ctrl` is not a
// live player controller.
//
// LOG HYGIENE: the code is a single-use secret. Only its LENGTH is ever logged.
static void handle_link(void* ctrl, int64_t uid, const std::string& char_name,
                        const link::Parsed& p) {
    const char* reply = nullptr;
    const char* what  = nullptr;
    if (uid == 0) {
        reply = kLinkNoId;
        what  = "no character id (uid 0): not submitted";
    } else if (!p.ok) {
        reply = (p.error == link::Error::TooLong) ? kLinkBad : kLinkUsage;
        what  = (p.error == link::Error::TooLong) ? "code too long" : "no code";
    } else if (!g_link_rl.allow(uid, (uint64_t)GetTickCount64())) {
        reply = kLinkSlow;
        what  = "rate-limited";
    } else {
        wire::LinkRequest r;
        r.code      = p.code;
        r.uid       = std::to_string(uid);
        r.char_name = char_name;
        // push() == false means the queue was full and the OLDEST submission was dropped:
        // somebody who was told "submitted" silently was not (review I4). Rare (50 distinct
        // submissions inside one worker second) but it must be visible, not silent.
        if (!g_links.push(std::move(r)) && g_api)
            g_api->Log("[QAConanChat] /link queue FULL (cap 50): an older submission was dropped");
        reply = kLinkAck;
        what  = "queued";
    }
    ReplyLine rl;
    rl.ctrl = ctrl;
    rl.uid  = uid;
    rl.text = reply;
    g_replies.push(std::move(rl));       // delivered by inject_task on the game thread
    if (g_api)
        g_api->Log("[QAConanChat] /link from %s (uid %s): %s (code len %u)",
                   char_name.empty() ? "?" : char_name.c_str(),
                   std::to_string(uid).c_str(), what, (unsigned)p.code.size());
}

// Chat hook — runs on the GAME THREAD. Read the ChatRpcData, enqueue, never block, and
// ALWAYS let the player's own message through (CONAN_CONTINUAR) — unless it is the link
// COMMAND ("/link" or "!link"), which is swallowed (CONAN_CANCELAR) so the code never
// leaves this server.
extern "C" ConanAcao AoFalar(ConanChamada* c) {
    bool swallow = false;                           // set ONLY for a recognised /link command
    try {
        if (!g_api || !c || !c->Obj) return CONAN_CONTINUAR;
        unsigned char chat[128];
        if (g_api->LerParm(c, 0, chat, sizeof(chat))) {
            // Cache the first chat's POD scaffold as an inject template (single-shot, guarded
            // against the ~0.1% off-thread ProcessEvent double-entry). Only the POD bytes
            // (timestamp/flags) are reused — channel/uid are hardcoded at inject, so the old
            // "first message poisons the channel" risk is gone and any first message will do.
            if (!g_have_template.load()) {
                if (!g_capturing.exchange(true)) {
                    std::memcpy(g_template, chat, sizeof(chat));
                    g_have_template.store(true);
                }
            }
            int64_t uidv = 0;
            std::memcpy(&uidv, chat + CHAT_UID_I64, sizeof(uidv));   // 0x038 is int64, not text
            const std::string text = read_fs(chat, CHAT_TEXT);
            const std::string name = read_fs(chat, CHAT_NAME);

            // COMMAND CHECK FIRST, and it is a PURE string test (LinkCommand.h): decided
            // before anything can throw, so a fault later still swallows the line instead of
            // spilling a link code into Global chat.
            const link::Parsed lp = link::parse(text);
            if (lp.is_command) {
                swallow = true;
                handle_link(c->Obj, uidv, name, lp);
                return CONAN_CANCELAR;             // never queued to the relay, never broadcast
            }

            ChatMessage m;
            m.server_id = g_cfg.server_id;
            m.uid      = std::to_string(uidv);
            m.name     = name;
            m.channel  = read_fs(chat, CHAT_CHANNEL);
            m.text     = text;
            m.steam_id = "";                       // not in ChatRpcData; P3/agent can resolve
            m.ts       = (long long)std::time(nullptr);
            g_out.push(std::move(m));              // thread-safe, drop-oldest
            g_captured.fetch_add(1, std::memory_order_relaxed);   // counter only; no I/O
        }
    } catch (...) {
        // never let the plugin break chat
    }
    // ALWAYS for ordinary talk. `swallow` is only ever true once a /link line was
    // recognised, so a fault after that point still keeps the code out of chat.
    return swallow ? CONAN_CANCELAR : CONAN_CONTINUAR;
}

// Worker thread — OFF the game thread. Drains the OUT queue (and the /link queue), wraps
// each message in a chat.message envelope and each submission in a link.request envelope,
// and POSTs ONE {"events":[...]} body to /v1/plugin/events — one seq stream, one stamp. Every
// 60 ticks it also emits a server.heartbeat envelope (its own POST, so a heartbeat can
// never delay or fail a chat batch). Each POST is bounded by the WinHTTP timeout; the
// in-flight session handle is published so shutdown can abort it.
static void worker() {
    unsigned long ticks = 0;
    while (g_running.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        try {
            std::vector<ChatMessage>      batch = g_out.drain();
            std::vector<wire::LinkRequest> links = g_links.drain();
            if (!batch.empty() || !links.empty()) {
                const std::string captured_at = iso_now();   // one stamp per batch
                std::vector<std::string> envelopes;
                envelopes.reserve(batch.size() + links.size());
                for (const auto& m : batch)
                    envelopes.push_back(wire::chat_envelope(++g_seq, captured_at, m));
                for (const auto& r : links)      // /link rides the SAME batch and seq stream
                    envelopes.push_back(wire::link_request_envelope(++g_seq, captured_at, r));
                bool ok = tx::post_json(g_cfg, kEventsPath, wire::events_body(envelopes),
                                        &g_req_worker);
                if (ok) g_sent_ok.fetch_add(envelopes.size(), std::memory_order_relaxed);
                else    g_sent_failed.fetch_add(envelopes.size(), std::memory_order_relaxed);
                if (g_api)
                    g_api->Log("[QAConanChat] POST %s %u event(s) (%u link) -> %s",
                               kEventsPath, (unsigned)envelopes.size(), (unsigned)links.size(),
                               ok ? "OK" : "FAIL");
            }
            if ((++ticks % kHeartbeatTicks) == 0) {
                wire::Heartbeat h;
                h.plugin_build  = QCC_BUILD;
                h.queue_depth   = (unsigned long long)g_out.size();
                h.queue_dropped = (unsigned long long)g_out.dropped();
                h.captured      = g_captured.load(std::memory_order_relaxed);
                h.sent_ok       = g_sent_ok.load(std::memory_order_relaxed);
                h.sent_failed   = g_sent_failed.load(std::memory_order_relaxed);
                h.poll_state    = g_poll_inflight.load() ? "inflight" : "idle";
                bool hb = tx::post_json(g_cfg, kEventsPath,
                                        wire::events_body({wire::heartbeat_envelope(
                                            ++g_seq, iso_now(), h)}),
                                        &g_req_worker);
                if (g_api)
                    // %u + (unsigned) casts: the loader's Log formats through the CRT that
                    // Wine provides, where %llu is not dependable (house style, P2).
                    // link/reply drops ride the LOG line only: the heartbeat payload is a
                    // pinned contract with the agent and is not widened here (review I4).
                    g_api->Log("[QAConanChat] heartbeat %s: captured=%u ok=%u failed=%u "
                               "out-dropped=%u in-dropped=%u link-dropped=%u reply-dropped=%u poll=%s",
                               hb ? "OK" : "FAIL",
                               (unsigned)h.captured, (unsigned)h.sent_ok, (unsigned)h.sent_failed,
                               (unsigned)g_out.dropped(), (unsigned)g_in.dropped(),
                               (unsigned)g_links.dropped(), (unsigned)g_replies.dropped(),
                               h.poll_state.c_str());
            }
        } catch (...) {
            // worker never dies
        }
    }
}

// Runs on the GAME THREAD (a repeating task registered in Carregar) — the loader elects and
// guarantees that thread, which is why EVERY game call this plugin makes happens here.
// Drains inbound relay lines (broadcast to every controller) and queued /link answers
// (targeted at the invoker's controller only), injecting each through inject_one — which
// builds a FRESH ChatRpcData + FRESH FStrings PER call: ProcessEvent frees the FString Data
// pointers on return, so one shared set would double-free/UAF for the next controller.
static void inject_task(void*) {
    try {
        if (!g_api || !g_have_template.load()) return;   // need a Global template from a prior chat
        std::vector<OutboxLine> lines   = g_in.drain();
        std::vector<ReplyLine>  replies = g_replies.drain();
        if (lines.empty() && replies.empty()) return;
        void* ctrls[128];
        int n = g_api->FindObjects("ConanPlayerController", ctrls, 128, 1);
        if (n <= 0) {                                    // nobody home -> no FStrings leaked
            if (!replies.empty())
                g_api->Log("[QAConanChat] %u queued /link replies dropped: no controllers online",
                           (unsigned)replies.size());
            return;
        }
        for (const auto& ln : lines) {
            std::string from = ln.from.empty() ? std::string("Discord") : ln.from;
            for (int k = 0; k < n; ++k)
                inject_one(ctrls[k], from, ln.text, g_template);   // fresh FStrings per controller
            g_api->Log("[QAConanChat] injected [%s] %s -> %d controllers",
                       from.c_str(), truncate_preview(ln.text).c_str(), n);
        }
        // Targeted /link answers: ONE controller each, and only if that controller is STILL
        // in the live list. A controller destroyed since the command (logout, GC) is simply
        // skipped — the plugin never calls a game function on a pointer it cannot re-find.
        for (const auto& r : replies) {
            bool live = false;
            for (int k = 0; k < n && !live; ++k) live = (ctrls[k] == r.ctrl);
            if (!live) {
                g_api->Log("[QAConanChat] /link reply for uid %s dropped: controller gone",
                           std::to_string(r.uid).c_str());
                continue;
            }
            inject_one(r.ctrl, "Discord", r.text, g_template);   // invoker only, fresh FStrings
            g_api->Log("[QAConanChat] /link reply -> uid %s", std::to_string(r.uid).c_str());
        }
    } catch (...) {
        // never let an inject fault escape onto the game thread
    }
}

// Sets the heartbeat's poll_state for the life of a scope, exception-safe.
struct InflightGuard {
    InflightGuard()  { g_poll_inflight.store(true); }
    ~InflightGuard() { g_poll_inflight.store(false); }
};

// Poller thread — OFF the game thread. Long-polls /v1/plugin/outbox, parses the
// {"commands":[...]} body and enqueues each chat.send; the repeating game-thread
// inject_task drains and injects. Control kinds are acknowledged in the log (noop in v1)
// and rejected commands are logged by id only — never text, never sender names.
// Fast-empty (connection refused) => ~15s backoff; timeout-empty (agent up, no
// commands) => immediate re-poll.
static void poller() {
    while (g_running.load()) {
        try {
            int pw = g_cfg.poll_wait_s > 0 ? g_cfg.poll_wait_s : 25;
            uint64_t t0 = (uint64_t)GetTickCount64();
            std::string body;
            {
                InflightGuard inflight;
                body = tx::get_longpoll(g_cfg, kOutboxPath + std::to_string(pw), &g_req_poller);
            }
            uint64_t dt = (uint64_t)GetTickCount64() - t0;
            if (!body.empty()) {
                std::vector<wire::Command> cmds;
                std::vector<std::string> rejected;
                if (!wire::parse_commands(body, cmds, rejected)) {
                    if (g_api)
                        g_api->Log("[QAConanChat] outbox body unusable "
                                   "(no {\"commands\":[...]}) -- %u bytes ignored",
                                   (unsigned)body.size());
                } else {
                    for (const auto& c : cmds) {
                        if (c.kind == "chat.send") {
                            OutboxLine ln;
                            ln.from = wire::render_from(c);
                            ln.text = c.text;
                            g_in.push(ln);              // inject_task (repeating) drains it
                        } else if (g_api) {
                            g_api->Log("[QAConanChat] command %s acknowledged (noop v1)",
                                       c.kind.c_str());
                        }
                    }
                    if (g_api)
                        for (const auto& id : rejected)
                            g_api->Log("[QAConanChat] outbox command rejected: id=%s",
                                       id.c_str());   // ids ONLY (log hygiene)
                }
            } else if (dt < 3000) {
                for (int s = 0; s < 15 && g_running.load(); ++s)
                    std::this_thread::sleep_for(std::chrono::seconds(1));   // agent down: back off
            }
        } catch (...) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }
}

static std::string read_file(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::string();
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// config.json lives next to the DLL: <Win64>/Conan-Api/Plugins/QAConanChat/config.json
static std::string config_path() {
    HMODULE hmod = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)&AoFalar, &hmod) || !hmod) {
        return std::string();   // caller treats "" as unreadable -> config INVALID, transport disabled
    }
    char path[MAX_PATH];
    path[0] = '\0';
    if (!GetModuleFileNameA(hmod, path, MAX_PATH)) return std::string();
    std::string s(path);
    auto slash = s.find_last_of("\\/");
    std::string dir = (slash == std::string::npos) ? std::string(".") : s.substr(0, slash);
    return dir + "\\config.json";
}

extern "C" __declspec(dllexport)
void ConanPluginCarregar(const ConanApiTabela* api) {
    if (!api || api->tamanho < sizeof(ConanApiTabela)) return;
    g_api = api;

    std::string cfgpath = config_path();
    std::vector<std::string> bad;
    g_cfg = parse_config(read_file(cfgpath), bad);
    if (!g_cfg.valid) {
        g_api->Log("[QAConanChat] config INVALID at %s -- transport DISABLED",
                   cfgpath.empty() ? "<own module not found>" : cfgpath.c_str());
        for (const auto& k : bad) g_api->Log("[QAConanChat]   bad key: %s", k.c_str());  // NAMES only
        return;   // fail closed: no hook, no threads
    }
    if (!g_api->Pronta()) { g_api->Log("[QAConanChat] reflection unavailable -- disabled"); return; }

    g_hook_id = g_api->HookProcessEvent("ServerSendChatMessage", AoFalar, nullptr, 100);
    g_api->Log("[QAConanChat] chat hook -> id %u %s; server_id=%s url=%s",
               g_hook_id, g_hook_id ? "" : "(FAILED TO HOOK)", g_cfg.server_id.c_str(), g_cfg.base_url.c_str());

    g_running.store(true);
    g_worker = new std::thread(worker);
    g_poller = new std::thread(poller);
    g_inj_task_id = g_api->AgendarNaThreadDoJogo(inject_task, 1, nullptr, 1);   // repeating, game thread
    g_api->Log("[QAConanChat] build %s: chat OUT worker (POST %s) + IN poller (GET %sN) started "
               "(out cap 500, in cap 200, timeout %ds, poll %ds, roster_key=%s)",
               QCC_BUILD, kEventsPath, kOutboxPath, g_cfg.timeout_s, g_cfg.poll_wait_s,
               g_cfg.roster_present ? "present" : "absent");
}

extern "C" __declspec(dllexport)
void ConanPluginDescarregar(void) {
    g_running.store(false);
    // Stop callers into g_api FIRST so nothing fires after we return / the DLL unmaps.
    if (g_api) {
        if (g_hook_id)     g_api->RemoverHook(g_hook_id);
        if (g_inj_task_id) g_api->CancelarAgendamento(g_inj_task_id);
    }
    // Abort any in-flight WinHTTP so the joins return promptly instead of waiting out the poll.
    if (HINTERNET r = g_req_worker.exchange(nullptr)) WinHttpCloseHandle(r);
    if (HINTERNET r = g_req_poller.exchange(nullptr)) WinHttpCloseHandle(r);
    if (g_worker) { if (g_worker->joinable()) g_worker->join(); delete g_worker; g_worker = nullptr; }
    if (g_poller) { if (g_poller->joinable()) g_poller->join(); delete g_poller; g_poller = nullptr; }
    if (g_api) g_api->Log("[QAConanChat] unloaded");
    // g_api left as-is: the loader's table outlives the plugin and nothing touches it now.
}
