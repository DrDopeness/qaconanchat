#pragma once
#include <deque>
#include <mutex>
#include <vector>
#include <cstddef>
#include <iterator>
#include <utility>
template<class T> class BoundedQueue {
    std::deque<T> q_; mutable std::mutex m_; size_t cap_; size_t dropped_ = 0;
public:
    explicit BoundedQueue(size_t cap): cap_(cap) {}
    bool push(T v) { std::lock_guard<std::mutex> l(m_);
        if (cap_==0){ ++dropped_; return false; }   // zero cap: pop_front would be UB
        bool ok=true; if (q_.size()>=cap_){ q_.pop_front(); ++dropped_; ok=false; }
        q_.push_back(std::move(v)); return ok; }
    std::vector<T> drain(){ std::lock_guard<std::mutex> l(m_);
        std::vector<T> out(std::make_move_iterator(q_.begin()),
                           std::make_move_iterator(q_.end())); q_.clear(); return out; }
    size_t dropped() const { std::lock_guard<std::mutex> l(m_); return dropped_; }
    // Instantaneous depth (heartbeat telemetry). A snapshot, not a reservation.
    size_t size() const { std::lock_guard<std::mutex> l(m_); return q_.size(); }
};
