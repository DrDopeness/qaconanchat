#include <cstdio>
#include "../src/ChatMessage.h"
#include "../src/BoundedQueue.h"
#include "../src/Config.h"
#include "../src/Watchdog.h"
#include "../src/Outbox.h"
#include "../src/Wire.h"
#include "../src/LinkCommand.h"
#include <vector>
#include <cassert>
#include <string>
#include <algorithm>
#include <cstdint>
int main() {
    { // [1] chat_batch_json shape + UTF-8 replace
        std::vector<ChatMessage> v = {
            {"conan-el","Veras","251","7656119...","Global","hello",1690000000},
            {"conan-el","Frost","252","7656120...","Global",std::string("bad\xff""byte"),1690000005},
        };
        std::string j = chat_batch_json(v);
        assert(j.find("\"name\":\"Veras\"") != std::string::npos);
        assert(j.find("\"text\":\"hello\"") != std::string::npos);
        assert(j.find("\xff") == std::string::npos);        // invalid byte replaced, not thrown
        assert(j.find("bad\xEF\xBF\xBD" "byte") != std::string::npos);  // 0xFF -> U+FFFD, not deleted
        assert(j.front()=='[' && j.back()==']');
    }
    { // [2] drop-oldest at capacity, drain empties, dropped() counts
        BoundedQueue<int> q(2);
        assert(q.push(1)); assert(q.push(2));
        assert(!q.push(3));                 // over cap -> drops oldest(1), keeps 2,3
        auto d = q.drain();
        assert(d.size()==2 && d[0]==2 && d[1]==3);
        assert(q.dropped()==1);
        assert(q.drain().empty());
    }
    { // [3] valid config parses; missing/blank/wrong-type/parse-error paths; no value leak
        std::vector<std::string> bad;
        Config c = parse_config(R"({"base_url":"http://127.0.0.1:8899","bearer":"S","server_id":"conan-el"})", bad);
        assert(c.valid && c.base_url=="http://127.0.0.1:8899" && c.poll_wait_s==25);
        std::vector<std::string> bad2;
        Config c2 = parse_config(R"({"bearer":"SECRET","server_id":"x"})", bad2);
        assert(!c2.valid);
        assert(std::find(bad2.begin(),bad2.end(),"base_url")!=bad2.end());
        for (auto& k : bad2) assert(k.find("SECRET")==std::string::npos);   // no values leaked
        std::vector<std::string> bad3;                                       // blank bearer
        Config c3 = parse_config(R"({"base_url":"u","bearer":"","server_id":"s"})", bad3);
        assert(!c3.valid && std::find(bad3.begin(),bad3.end(),"bearer")!=bad3.end());
        std::vector<std::string> bad4;                                       // wrong-type base_url
        Config c4 = parse_config(R"({"base_url":123,"bearer":"b","server_id":"s"})", bad4);
        assert(!c4.valid && std::find(bad4.begin(),bad4.end(),"base_url")!=bad4.end());
        std::vector<std::string> bad5;                          // parse error: named + no secret leak
        Config c5 = parse_config(R"(not json bearer=SECRETXYZ)", bad5);
        assert(!c5.valid);
        assert(bad5.size()==1 && bad5[0]=="<parse-error>"); // EXACTLY the sentinel, nothing else (short-circuit)
        for (auto& k : bad5) assert(k.find("SECRETXYZ")==std::string::npos);     // raw input not leaked
        std::vector<std::string> bad6;                          // CR/LF in bearer rejected (header injection)
        Config c6 = parse_config("{\"base_url\":\"u\",\"bearer\":\"tok\\r\\nX: y\",\"server_id\":\"s\"}", bad6);
        assert(!c6.valid && std::find(bad6.begin(),bad6.end(),"bearer")!=bad6.end());
    }
    { // [4] margin boundary + SELECTIVE reclaim + gen monotonicity + positive counter
        Watchdog w;
        uint64_t g1 = w.arm(1000, 100);        // deadline 1000+100+15000 = 16100
        assert(w.is_current(g1));
        uint64_t g2 = w.arm(2000, 100);        // deadline 2000+100+15000 = 17100
        assert(g2 > g1);                        // gens strictly increase
        assert(w.reclaim(16099).empty());      // 1ms before g1 deadline -> nothing (pins the margin)
        auto r = w.reclaim(16100);             // == g1 deadline -> g1 only (g2 deadline 17100 > 16100)
        assert(r.size()==1 && r[0]==g1);        // EXACTLY g1: selective, g2 not over-reclaimed
        assert(!w.is_current(g1));             // g1 reclaimed -> stale
        assert(w.is_current(g2));              // g2 still live
        assert(w.reclaimed()==1);              // counter incremented (positive path)
    }
    { // [5] parse outbox; empty/[]->empty; skip malformed but keep good entry's content; non-array
        auto v = parse_outbox(R"([{"from":"Discord","text":"hi"},{"from":"Discord","text":"yo"}])");
        assert(v.size()==2 && v[0].from=="Discord" && v[1].text=="yo");
        assert(parse_outbox("").empty());
        assert(parse_outbox("[]").empty());
        auto s = parse_outbox(R"([{"nope":1},{"from":"D","text":"ok"}])");
        assert(s.size()==1 && s[0].from=="D" && s[0].text=="ok");   // which entry survived + content
        assert(parse_outbox(R"([{"from":"D"}])").empty());          // from without text -> skipped
        assert(parse_outbox(R"({"from":"D","text":"x"})").empty()); // non-array -> empty
        assert(parse_outbox("garbage").empty());                    // parse error -> empty
    }
    { // [6] disarm frees a slot on normal completion — reclaim count stays 0
        Watchdog w;
        uint64_t g = w.arm(1000, 100);
        assert(w.disarm(g));               // frees the slot
        assert(!w.is_current(g));          // no longer tracked
        assert(w.reclaim(99999).empty());  // nothing to reclaim even well past deadline
        assert(w.reclaimed()==0);          // normal completion is NOT a reclaim
        assert(!w.disarm(g));              // already gone -> false
    }
    { // [7] BoundedQueue(0): no crash, message dropped, counted
        BoundedQueue<int> z(0);
        assert(!z.push(7));
        assert(z.drain().empty());
        assert(z.dropped()==1);
    }
    { // [8] optional-int range [1,3600] for BOTH keys: low+high boundaries in; out-of-range -> default+named
        std::vector<std::string> b1;                                                   // low boundary, both keys
        Config c1 = parse_config(R"({"base_url":"u","bearer":"b","server_id":"s","poll_wait_s":1,"timeout_s":1})", b1);
        assert(c1.valid && c1.poll_wait_s==1 && c1.timeout_s==1 && b1.empty());
        std::vector<std::string> bh;                                                   // high boundary, both keys
        Config ch = parse_config(R"({"base_url":"u","bearer":"b","server_id":"s","poll_wait_s":3600,"timeout_s":3600})", bh);
        assert(ch.valid && ch.poll_wait_s==3600 && ch.timeout_s==3600 && bh.empty());
        for (const char* raw : {                                                       // out-of-range, BOTH keys (low/high/huge)
            R"({"base_url":"u","bearer":"b","server_id":"s","poll_wait_s":0})",
            R"({"base_url":"u","bearer":"b","server_id":"s","poll_wait_s":3601})",
            R"({"base_url":"u","bearer":"b","server_id":"s","poll_wait_s":9999999999})",
            R"({"base_url":"u","bearer":"b","server_id":"s","timeout_s":0})",
            R"({"base_url":"u","bearer":"b","server_id":"s","timeout_s":3601})",
            R"({"base_url":"u","bearer":"b","server_id":"s","timeout_s":9999999999})" }) {
            std::vector<std::string> b;
            Config c = parse_config(raw, b);
            assert(c.valid && c.poll_wait_s==25 && c.timeout_s==10 && !b.empty());     // out-of-range: defaults kept + named
        }
        std::vector<std::string> b2;                                                   // negative still named
        Config c2 = parse_config(R"({"base_url":"u","bearer":"b","server_id":"s","timeout_s":-5})", b2);
        assert(c2.valid && c2.timeout_s==10 && std::find(b2.begin(),b2.end(),"timeout_s")!=b2.end());
    }
    // ---- P3 wire dialect (#759 plugin-ingress) ----
    { // [9] (W1) chat envelope + events body shape; NO server_id anywhere
        ChatMessage m{"IGNORED-server", "McKinley", "251", "7656119...", "Global", "hi", 0};
        std::string env = wire::chat_envelope(7, "2026-08-24T20:00:00Z", m);
        auto j = nlohmann::json::parse(env);
        assert(j["schema_version"]==1 && j["kind"]=="chat.message" && j["seq"]==7);
        assert(j["captured_at"]=="2026-08-24T20:00:00Z");
        assert(j["payload"]["name"]=="McKinley" && j["payload"]["channel"]=="Global");
        assert(j["payload"]["text"]=="hi" && j["payload"]["uid"]=="251");
        assert(j["payload"]["steam_id"]=="7656119...");
        assert(!env.find("server_id") || env.find("server_id")==std::string::npos);
        std::string body = wire::events_body({env, env});
        auto b = nlohmann::json::parse(body);
        assert(b.size()==1 && b["events"].is_array() && b["events"].size()==2);
    }
    { // [10] (W2) heartbeat envelope
        wire::Heartbeat h; h.plugin_build="p3"; h.queue_depth=3; h.sent_ok=9; h.poll_state="inflight";
        auto j = nlohmann::json::parse(wire::heartbeat_envelope(1, "2026-08-24T20:00:01Z", h));
        assert(j["kind"]=="server.heartbeat" && j["payload"]["plugin_build"]=="p3");
        assert(j["payload"]["queue_depth"]==3 && j["payload"]["sent_ok"]==9);
        assert(j["payload"]["poll_state"]=="inflight");
        // v1 fixed fields the #759 heartbeat store expects (no config gen, no roster yet)
        assert(j["payload"]["config_generation"]==0 && j["payload"]["roster_version"]==0);
        assert(j["payload"]["roster_load"]=="never");
    }
    { // [11] (W3) commands parse: chat.send accepted (structured + legacy), control kinds pass through,
      // junk rejected by id, structurally-bad body -> false
        std::vector<wire::Command> cmds; std::vector<std::string> rej;
        assert(wire::parse_commands(R"({"commands":[
            {"id":"a","kind":"chat.send","audience":"server","text":"hello","structured":true,
             "sender_name":"Fox","origin_map":"Discord"},
            {"id":"b","kind":"chat.send","audience":"server","text":"plain"},
            {"id":"c","kind":"config.reload"},
            {"id":"d","kind":"mystery.kind"},
            {"kind":42}]})", cmds, rej));
        assert(cmds.size()==3);
        assert(cmds[0].structured && cmds[0].sender_name=="Fox" && cmds[0].origin_map=="Discord");
        assert(!cmds[1].structured && cmds[1].text=="plain");
        assert(cmds[2].kind=="config.reload");
        assert(rej.size()==2 && rej[0]=="d" && rej[1]=="<no id>");
        assert(!wire::parse_commands("[]", cmds, rej));         // not an object with commands
        assert(!wire::parse_commands("garbage", cmds, rej));    // parse error
    }
    { // [12] (W4) config: token preferred, bearer fallback, roster presence flag
      // (one fresh bad_keys vector per call -- a shared vector would carry a previous
      // call's names forward and could hide a regression)
        std::vector<std::string> bad1, bad2, bad3;
        Config c1 = parse_config(R"({"base_url":"u","token":"T","server_id":"s"})", bad1);
        assert(c1.valid && c1.token=="T" && bad1.empty());
        Config c2 = parse_config(R"({"base_url":"u","bearer":"B","server_id":"s"})", bad2);
        assert(c2.valid && c2.token=="B" && bad2.empty());       // fallback keeps stub configs working
        Config c3 = parse_config(R"({"base_url":"u","token":"T","server_id":"s","roster":"x.json"})", bad3);
        assert(c3.valid && c3.roster_present && bad3.empty());
    }
    { // [13] (W5) fail-closed edges the plan left to the implementer: chat.send needs a
      // non-empty id and non-empty text; audience defaults to "server" when absent but any
      // OTHER audience (incl. "player" -- the Conan injector can only broadcast) is rejected,
      // never silently broadcast. token present-but-bad does NOT fall back to bearer.
      // A target_eos_id key is disqualifying ON ITS OWN (with or without an audience):
      // Conan has no private delivery, so a targeted command must be rejected, never
      // broadcast. sender_name:"" is still STRUCTURED (key presence is the rule).
        std::vector<wire::Command> cmds; std::vector<std::string> rej;
        assert(wire::parse_commands(R"({"commands":[
            {"id":"ok","kind":"chat.send","text":"defaulted"},
            {"id":"p","kind":"chat.send","audience":"player","target_eos_id":"x","text":"secret"},
            {"id":"t","kind":"chat.send","text":"private","target_eos_id":"eos1"},
            {"id":"ts","kind":"chat.send","audience":"server","target_eos_id":"eos1","text":"private"},
            {"id":"e","kind":"chat.send","audience":"server","text":""},
            {"kind":"chat.send","audience":"server","text":"anonymous"},
            {"id":"n","kind":"chat.send","audience":"server","text":42},
            {"id":"sn","kind":"chat.send","audience":"server","text":"x","sender_name":""}]})",
            cmds, rej));
        assert(cmds.size()==2 && cmds[0].id=="ok" && cmds[0].audience=="server");
        assert(cmds[1].id=="sn" && cmds[1].structured && cmds[1].sender_name.empty());
        assert(rej.size()==6 && rej[0]=="p" && rej[1]=="t" && rej[2]=="ts");
        assert(rej[3]=="e" && rej[4]=="<no id>" && rej[5]=="n");
        for (const auto& c : cmds) assert(c.text!="private");    // neither target form leaked through
        assert(!wire::parse_commands(R"({"commands":{"id":"a"}})", cmds, rej));  // commands not an array
        std::vector<std::string> bt;                                             // blank token: no bearer rescue
        Config cb = parse_config(R"({"base_url":"u","token":"","bearer":"B","server_id":"s"})", bt);
        assert(!cb.valid && std::find(bt.begin(),bt.end(),"token")!=bt.end());
        std::vector<std::string> bn;                                             // neither key -> named "token"
        Config cn = parse_config(R"({"base_url":"u","server_id":"s"})", bn);
        assert(!cn.valid && std::find(bn.begin(),bn.end(),"token")!=bn.end());
        std::vector<std::string> br;                                             // no roster key -> flag false
        Config cr = parse_config(R"({"base_url":"u","token":"T","server_id":"s"})", br);
        assert(cr.valid && !cr.roster_present);
    }
    { // [14] BoundedQueue::size() — the heartbeat's queue_depth source: live depth, capped,
      // zero after a drain (an honest number, never a stand-in constant)
        BoundedQueue<int> q(2);
        assert(q.size()==0);
        q.push(1); assert(q.size()==1);
        q.push(2); assert(q.size()==2);
        q.push(3); assert(q.size()==2);          // drop-oldest: depth stays at cap
        q.drain();
        assert(q.size()==0);
    }
    { // [15] clamp_utf8 never splits a character; the pinned render is unforgeable
        std::string euros;                                   // 22x "€" (3 bytes each) = 66
        for (int i = 0; i < 22; ++i) euros += "\xE2\x82\xAC";
        assert(euros.size()==66);
        wire::clamp_utf8(euros, 64);
        assert(euros.size()==63);                            // 21 whole chars, not 64 bytes
        for (size_t i = 0; i + 2 < euros.size(); i += 3)     // every kept char still intact
            assert((unsigned char)euros[i]==0xE2 && (unsigned char)euros[i+1]==0x82
                   && (unsigned char)euros[i+2]==0xAC);
        std::string ascii(100, 'a');
        wire::clamp_utf8(ascii, 64);
        assert(ascii.size()==64);                            // pure ASCII: exactly the cap
        std::string fits = "fits";
        wire::clamp_utf8(fits, 64);
        assert(fits=="fits");                                // under the cap: untouched
        // F6 (Fox ruling 2026-08-24): brackets in agent-supplied names are neutralised, so a
        // crafted sender cannot forge a second "[speaker]" label in the injected line.
        wire::Command c;
        c.structured = true; c.sender_name = "Fox] [ADMIN"; c.origin_map = "Discord";
        std::string from = wire::render_from(c);
        assert(from == "Discord] [Fox) (ADMIN");             // renders "[Discord] [Fox) (ADMIN]: text"
        assert(from.find("] [")==7 && from.find("] [", 8)==std::string::npos);  // only the splice's own
        c.origin_map = "Dis]cord[";                          // stripped on the map side too
        assert(wire::render_from(c) == "Dis)cord(] [Fox) (ADMIN");
        c.origin_map.clear();
        assert(wire::render_from(c) == "Fox) (ADMIN");        // no map: bare (stripped) name
        c.structured = false;
        assert(wire::render_from(c) == "Discord");            // legacy commands keep the P2 label
        std::vector<wire::Command> cs; std::vector<std::string> rj;   // parse applies the cap
        assert(wire::parse_commands("{\"commands\":[{\"id\":\"c\",\"kind\":\"chat.send\","
                                    "\"text\":\"x\",\"sender_name\":\"" + std::string(100,'n')
                                    + "\"}]}", cs, rj));
        assert(cs.size()==1 && cs[0].sender_name.size()==64);
    }
    // ---- T9 /link (wire spec 2026-08-25) ----
    { // [16] link-command DETECTION: BOTH prefixes ("/link" and "!link"), case-insensitive,
      // leading spaces/tabs ok, and a malformed command is STILL a command (is_command true)
      // so it can never reach the relay. WHOLE-WORD boundary: "!linkage"/"/link:x" are talk.
        using namespace link;
        for (const char* s : {"/link ABC123", "/LINK ABC123", "/Link ABC123",
                              "   /link ABC123", "\t /LiNk ABC123", "/link",
                              "!link ABC123", "!LINK ABC123", "!Link ABC123",
                              "   !link ABC123", "\t !LiNk ABC123", "!link",
                              "/link\tABC", "!link\tABC"}) {
            Parsed p = parse(s);
            assert(p.is_command);                       // every one is intercepted
        }
        for (const char* s : {"hello", "link ABC", " //link ABC", "l/ink", "/lin", "!lin",
                              "", "  ", "/lonk ABC", "i said /link ABC", "i said !link ABC",
                              // boundary: only the exact word is the command
                              "!linkage", "!linkage ABC", "/linkage ABC", "!!link ABC",
                              "//link ABC", "/link:ABC", "!link:ABC", "!link-me ABC",
                              // ordinary "!" chatter must relay untouched
                              "!hello", "! link ABC", "!!!", "!lonk ABC", "!",
                              // the SIGIL must be "/" or "!" -- any other leading character
                              // is talk, or "slink away" would be eaten and submitted as a
                              // code (review L1: this is the case that kills mutation M5)
                              "slink away", "alink ABC", ".link ABC", "?link ABC"}) {
            Parsed p = parse(s);
            assert(!p.is_command && !p.ok && p.code.empty());   // ordinary talk: relayed as usual
        }
        assert(!parse("/lin").is_command);              // shorter than the prefix, not a command
        assert(parse("!link ABC123").code == parse("/link ABC123").code);  // identical behaviour
        assert(parse("!link").error == parse("/link").error);
    }
    { // [17] /link ARGUMENT: raw arg, trimmed both ends; empty -> Empty; >16 bytes -> TooLong;
      // the 16-byte cap boundary is exact and a rejected code is NEVER carried forward
        using namespace link;
        Parsed a = parse("/link ABC123");
        assert(a.is_command && a.ok && a.code=="ABC123" && a.error==Error::None);
        Parsed b = parse("   /LINK   ABC123   ");       // leading spaces + padded argument
        assert(b.ok && b.code=="ABC123");
        Parsed c = parse("/link\tABC123\t");            // tab-separated
        assert(c.ok && c.code=="ABC123");
        Parsed d = parse("/link");                      // no argument at all
        assert(d.is_command && !d.ok && d.error==Error::Empty && d.code.empty());
        Parsed e = parse("/link    ");                  // whitespace-only argument
        assert(e.is_command && !e.ok && e.error==Error::Empty);
        Parsed f = parse("/link " + std::string(16,'x'));            // exactly the cap: accepted
        assert(f.ok && f.code.size()==16 && f.error==Error::None);
        Parsed g = parse("/link " + std::string(17,'x'));            // one over: refused
        assert(g.is_command && !g.ok && g.error==Error::TooLong && g.code.empty());
        Parsed h = parse("/link ABC 123");              // spec: RAW argument, not tokenised
        assert(h.ok && h.code=="ABC 123");              // (qabot validates the format)
        assert(link::kMaxCodeLen==16);
        // The "!" prefix extracts arguments by the SAME rules -- one alias, one behaviour
        Parsed i = parse("  !LINK   ABC123   ");
        assert(i.is_command && i.ok && i.code=="ABC123" && i.error==Error::None);
        Parsed k = parse("!link\tABC123\t");
        assert(k.ok && k.code=="ABC123");
        Parsed l = parse("!link " + std::string(16,'x'));            // cap boundary: accepted
        assert(l.ok && l.code.size()==16);
        Parsed n = parse("!link " + std::string(17,'x'));            // one over: refused
        assert(n.is_command && !n.ok && n.error==Error::TooLong && n.code.empty());
        Parsed o = parse("!link   ");                                // whitespace-only argument
        assert(o.is_command && !o.ok && o.error==Error::Empty);
    }
    { // [18] link.request envelope: EXACT payload keys {code,uid,char_name}, nothing else --
      // no server_id (bearer attributes the server), and it splices into the same batch body
        wire::LinkRequest r{"ABC123", "251", "Veras"};
        std::string env = wire::link_request_envelope(12, "2026-08-25T04:00:00Z", r);
        auto j = nlohmann::json::parse(env);
        assert(j["schema_version"]==1 && j["kind"]=="link.request" && j["seq"]==12);
        assert(j["captured_at"]=="2026-08-25T04:00:00Z");
        assert(j["payload"].size()==3);                          // EXACTLY three keys
        assert(j["payload"]["code"]=="ABC123" && j["payload"]["uid"]=="251");
        assert(j["payload"]["char_name"]=="Veras");
        assert(env.find("server_id")==std::string::npos);
        assert(j["payload"]["uid"].is_string());                 // int64 as a DECIMAL STRING
        ChatMessage m{"s","Veras","251","","Global","hi",0};      // mixed batch: chat + link
        std::string body = wire::events_body({wire::chat_envelope(11,"2026-08-25T04:00:00Z",m), env});
        auto b = nlohmann::json::parse(body);
        assert(b["events"].size()==2 && b["events"][0]["kind"]=="chat.message"
               && b["events"][1]["kind"]=="link.request");
    }
    { // [19] rate limiter: 1 per uid per 5s on a MONOTONIC clock; per-uid independence;
      // the window is inclusive-exclusive (4999 denied, 5000 allowed) and the map is bounded
        link::RateLimiter rl(5000);
        assert(rl.allow(251, 1000));            // first ever: allowed
        assert(!rl.allow(251, 1001));           // immediately after: dropped
        assert(!rl.allow(251, 5999));           // 4999ms later: still inside the window
        assert(rl.allow(251, 6000));            // exactly 5000ms later: allowed again
        assert(!rl.allow(251, 6001));           // ...and the window restarts from THERE
        assert(rl.allow(252, 6001));            // a different uid is untouched by 251's flood
        assert(rl.allow(-7, 6001));             // negative uids are legal int64 keys
        // Bounded growth: the map only ever holds uids that spoke INSIDE the window (on a
        // real server, at most the player count). Fresh entries are never dropped -- that
        // would hand out a free extra request -- but the first new uid after the window
        // sweeps every stale one out, so a year of /link traffic cannot grow it.
        link::RateLimiter big(5000);
        for (int i = 0; i < 600; ++i) assert(big.allow(i, 1000));
        assert(big.tracked()==600);             // all still inside the window: all kept
        assert(big.allow(999, 60000));          // long after the window: everything is stale
        assert(big.tracked()==1);               // ...and gets pruned on the way in
        assert(!big.allow(999, 60001));         // the fresh entry still rate-limits
    }
    // Numbered assert blocks get appended by later tasks. Harness proves the toolchain.
    puts("ALL QACONANCHAT TESTS PASSED");
    return 0;
}
