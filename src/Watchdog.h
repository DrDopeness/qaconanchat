#pragma once
#include <cstdint>
#include <cstddef>
#include <map>
#include <vector>
#include <mutex>

// Tracks in-flight transport dispatches by generation. Each arm() records a deadline
// (now + timeout + a fixed safety margin); reclaim() returns the generations whose
// deadline has passed so their slots can be freed and late callbacks self-discard.
class Watchdog {
    static constexpr uint64_t kMarginMs = 15000; // approved slack over the request timeout
    std::map<uint64_t, uint64_t> live_;          // gen -> deadline_ms (ordered by gen)
    uint64_t next_gen_ = 0;
    size_t reclaimed_ = 0;
    mutable std::mutex m_;
public:
    // Records a new in-flight dispatch; returns its rising generation id.
    uint64_t arm(uint64_t now_ms, uint64_t timeout_ms) {
        std::lock_guard<std::mutex> l(m_);
        uint64_t gen = ++next_gen_;
        live_[gen] = now_ms + timeout_ms + kMarginMs;
        return gen;
    }
    // Normal completion: frees the slot without counting a reclaim. Returns false if
    // the gen was already gone (reclaimed by the watchdog, or never armed).
    bool disarm(uint64_t gen) {
        std::lock_guard<std::mutex> l(m_);
        return live_.erase(gen) > 0;
    }
    // A generation is current while it is still tracked (not yet reclaimed).
    bool is_current(uint64_t gen) const {
        std::lock_guard<std::mutex> l(m_);
        return live_.find(gen) != live_.end();
    }
    // Returns and erases every generation whose deadline is at or before now_ms.
    std::vector<uint64_t> reclaim(uint64_t now_ms) {
        std::lock_guard<std::mutex> l(m_);
        std::vector<uint64_t> out;
        for (auto it = live_.begin(); it != live_.end(); ) {
            if (it->second <= now_ms) {
                out.push_back(it->first);
                ++reclaimed_;
                it = live_.erase(it);
            } else {
                ++it;
            }
        }
        return out;
    }
    size_t reclaimed() const {
        std::lock_guard<std::mutex> l(m_);
        return reclaimed_;
    }
};
