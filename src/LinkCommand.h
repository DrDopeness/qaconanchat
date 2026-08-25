#pragma once
// LinkCommand.h -- the /link chat command, PURE (no Conan-Api, no Windows headers), so
// every rule here is host-tested (tests/test_qaconanchat.cpp).
//
// T9 wire spec (2026-08-25): a chat line whose text starts with "/link" (case-insensitive,
// optional leading spaces) is a COMMAND -- it is NEVER queued to the OUT relay and never
// reaches Discord/other games. The code is the RAW argument after the command word, trimmed;
// the plugin does not validate its format beyond non-empty + a 16-byte cap (validation is
// server-side, in qabot's SelfLinkService).
//
// TWO PREFIXES, IDENTICAL BEHAVIOUR: "/link" and "!link" (Fox/coordinator amendment). The
// vendored SDK records a live experiment where the game CLIENT resolved an unknown
// "/command" locally and never sent it to the server (ExemploComando.cpp:111-131) -- which
// is why every SDK example uses "!". Accepting both means whichever prefix survives the
// client works, with no DLL rebuild after the live test; if both survive, both work.
//
// TOKEN BOUNDARY: the command word must be the WHOLE word -- "/link"/"!link" followed by
// end-of-line or a space/tab. "!linkage", "!!link", "/linkage", "/link:x" are ordinary talk
// and relay untouched. This is stricter than the spec's literal "starts with /link" and it
// is deliberate: no link code can hide in "/linkageX", while swallowing a player's real
// sentence (every "!"-prefixed line is ordinary chat the client DOES send) would be a
// visible bug. Recorded for Fox in task-9-plugin-report.md.
//
// Detection is deliberately SEPARATE from acceptance: a malformed "/link" line is still a
// command (is_command == true, ok == false) so it stays out of the relay and gets a
// targeted error reply instead of being broadcast to Discord.
#include <string>
#include <unordered_map>
#include <mutex>
#include <cstdint>
#include <cstddef>

namespace link {

// The 16-byte cap is the spec's; codes qabot issues are far shorter. A byte cap (not a
// character count) is what matters: the code rides a JSON payload and an FString.
inline constexpr std::size_t kMaxCodeLen = 16;
// The sigil is either of these; the word after it is always "link".
inline constexpr const char* kSigils = "/!";
inline constexpr const char* kWord   = "link";
inline constexpr std::size_t kWordLen   = 4;
inline constexpr std::size_t kPrefixLen = 5;   // sigil + word

enum class Error {
    None = 0,
    Empty,     // "/link" (or "!link") with no argument
    TooLong    // argument longer than kMaxCodeLen bytes
};

struct Parsed {
    bool  is_command = false;   // it IS the link command -> NEVER relayed, whatever else is true
    bool  ok         = false;   // a usable code was extracted
    std::string code;           // the raw trimmed argument (only when ok)
    Error error      = Error::None;
};

inline bool is_space(char ch) { return ch == ' ' || ch == '\t'; }

inline char lower_ascii(char ch) {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

// Parse a chat line. Leading spaces/tabs are skipped, the sigil is "/" or "!", the word
// match is ASCII case-insensitive, the word must END there (boundary rule above), and the
// argument is trimmed on BOTH ends (a trailing space from a mobile keyboard must not turn a
// good code into a bad one).
inline Parsed parse(const std::string& text) {
    Parsed p;
    std::size_t i = 0;
    while (i < text.size() && is_space(text[i])) ++i;
    if (text.size() - i < kPrefixLen) return p;               // too short to be the command
    if (text[i] != kSigils[0] && text[i] != kSigils[1]) return p;          // ordinary talk
    for (std::size_t k = 0; k < kWordLen; ++k)
        if (lower_ascii(text[i + 1 + k]) != kWord[k]) return p;            // ordinary talk
    // Whole-word only: "!linkage" / "/link:x" are talk, not this command.
    if (i + kPrefixLen < text.size() && !is_space(text[i + kPrefixLen])) return p;
    p.is_command = true;

    std::size_t b = i + kPrefixLen;
    std::size_t e = text.size();
    while (b < e && is_space(text[b])) ++b;
    while (e > b && is_space(text[e - 1])) --e;
    if (b >= e) { p.error = Error::Empty; return p; }
    if (e - b > kMaxCodeLen) { p.error = Error::TooLong; return p; }
    p.code.assign(text, b, e - b);
    p.ok = true;
    return p;
}

// One link.request per uid per window (5s per the spec). Monotonic milliseconds are passed
// IN (GetTickCount64 on the game thread) so the rule is host-testable.
//
// LOCKED even though the chat hook is a game-thread path: this plugin has already measured a
// ~0.1% off-thread ProcessEvent double-entry (see the template-capture guard in Main.cpp),
// and two concurrent inserts into an unordered_map corrupt it. The lock is held for a map
// lookup -- the same order of cost as the BoundedQueue push the hook already does.
//
// The map is pruned when it grows past kPruneAt so /link traffic cannot grow it without
// bound: only uids that spoke INSIDE the window are worth keeping, and the first new uid
// after a quiet spell sweeps the stale ones out. Fresh entries are never dropped -- that
// would hand somebody a free extra request.
class RateLimiter {
public:
    static constexpr std::size_t kPruneAt = 256;

    explicit RateLimiter(std::uint64_t window_ms = 5000) : window_ms_(window_ms) {}

    // true  => this request is permitted (and now_ms is recorded as the uid's last send)
    // false => inside the window: the caller DROPS the request and replies "slow down"
    bool allow(std::int64_t uid, std::uint64_t now_ms) {
        std::lock_guard<std::mutex> l(m_);
        auto it = last_.find(uid);
        if (it != last_.end() && now_ms >= it->second && (now_ms - it->second) < window_ms_)
            return false;
        if (it == last_.end() && last_.size() >= kPruneAt) prune(now_ms);
        last_[uid] = now_ms;
        return true;
    }

    std::size_t tracked() const { std::lock_guard<std::mutex> l(m_); return last_.size(); }

private:
    void prune(std::uint64_t now_ms) {          // caller holds m_
        for (auto it = last_.begin(); it != last_.end(); ) {
            if (now_ms >= it->second && (now_ms - it->second) >= window_ms_) it = last_.erase(it);
            else ++it;
        }
    }
    mutable std::mutex m_;
    std::unordered_map<std::int64_t, std::uint64_t> last_;
    std::uint64_t window_ms_;
};

} // namespace link
