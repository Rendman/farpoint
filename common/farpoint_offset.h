// The client's estimate of the host's clock (host_mono - client_mono), from PING/PONG exchanges on the control
// connection. Each exchange gives an offset whose error is at most half its round trip; the fastest exchange of
// the last second gives the best one (the least queueing in it). Only recent exchanges count: an NTP
// correction slews CLOCK_MONOTONIC too, by up to ~10 ms per second right after a FarStation boots (timesyncd's
// first sync), and an offset kept from the fastest exchange ever drifted that far off for tens of seconds.
#pragma once

#include <cstdint>
#include <deque>

namespace fp {

class ClockOffset {
public:
    static constexpr int64_t kWindowNs = 1000000000;   // exchanges older than this no longer count

    // One exchange: sent at client time t0, PONG with host time th, received at client time t1.
    void add(int64_t t0, int64_t th, int64_t t1) {
        int64_t rtt = t1 - t0;
        if (rtt < 0) return;
        while (!s_.empty() && s_.front().at < t1 - kWindowNs) s_.pop_front();
        // A slower exchange that is also older than a faster one can never be the best again.
        while (!s_.empty() && s_.back().rtt >= rtt) s_.pop_back();
        s_.push_back({t1, rtt, th - (t0 + rtt / 2)});
    }

    bool have() const { return !s_.empty(); }
    int64_t offset_ns() const { return s_.empty() ? 0 : s_.front().offset; }   // the window's fastest
    int64_t rtt_ns() const { return s_.empty() ? INT64_MAX : s_.front().rtt; }
    void reset() { s_.clear(); }

private:
    struct Sample { int64_t at, rtt, offset; };
    std::deque<Sample> s_;   // increasing rtt from the front: the front is the window's fastest
};

}  // namespace fp
