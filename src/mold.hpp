// MoldUDP64 (Nasdaq spec v1.00): sequencing, A/B line arbitration and gap
// recovery for a feed that arrives over lossy UDP.
//
//   packet  = [session 10 | sequence u64 | count u16] then count message blocks
//   block   = [length u16 | message]          (same framing as the daily files)
//   count 0 = heartbeat, 0xFFFF = end of session; both carry the NEXT sequence
//   request = same 20 bytes: first missing sequence, how many
//
// The exchange sends every packet on two independent lines. Receiver takes
// whichever copy comes first, throws the other away, holds back anything that
// arrives early, and hands messages to the book strictly in sequence. A hole
// that the second line hasn't filled after a short wait is requested again.
//
// No sockets in here: bytes in, messages and requests out, time passed in. That
// is what makes the loss, duplication and reordering cases testable.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "itch.hpp"

namespace lob::mold {

constexpr size_t kHeader = 20;
constexpr uint16_t kHeartbeat = 0, kEndOfSession = 0xFFFF;

inline void put_be(uint8_t* p, uint64_t v, int n) {
    for (int i = n - 1; i >= 0; --i) { p[i] = uint8_t(v); v >>= 8; }
}
inline void write_header(uint8_t* p, const char session[10], uint64_t seq, uint16_t count) {
    std::memcpy(p, session, 10);
    put_be(p + 10, seq, 8);
    put_be(p + 18, count, 2);
}

struct Request { uint64_t seq; uint16_t count; };

class Receiver {
  public:
    struct Config {
        uint64_t first_seq = 1;
        uint64_t reorder_wait_ns = 200'000;  // give the other line this long
        uint64_t retry_ns = 2'000'000;       // then ask, and ask again
        uint16_t max_request = 1000;
        uint64_t stale_gap_ns = 1'000'000;       // a hole open this long: stop quoting
        uint64_t stale_quiet_ns = 3'000'000'000; // heartbeats come about once a second
        size_t max_held = 1 << 16;           // early packets kept while waiting
    };
    struct Stats {
        uint64_t packets = 0, delivered = 0, duplicate_packets = 0, malformed = 0;
        uint64_t wrong_session = 0, gaps = 0, requests = 0, held_peak = 0, dropped_early = 0;
    };

    Receiver() : Receiver(Config{}) {}
    explicit Receiver(Config c) : cfg_(c), next_(c.first_seq), seen_(c.first_seq) {}

    // Returns the number of messages delivered (in order) because of this packet.
    template <class Deliver>
    size_t on_packet(const uint8_t* p, size_t n, uint64_t now, Deliver&& deliver) {
        ++stats_.packets;
        heard_at_ = now;
        if (n < kHeader) { ++stats_.malformed; return 0; }
        if (session_.empty()) session_.assign(reinterpret_cast<const char*>(p), 10);
        else if (std::memcmp(session_.data(), p, 10) != 0) { ++stats_.wrong_session; return 0; }

        const uint64_t seq = itch::be64(p + 10);
        const uint16_t count = itch::be16(p + 18);
        if (count == kHeartbeat || count == kEndOfSession) {
            if (count == kEndOfSession) end_ = seq;
            note_seen(seq, now);
            return 0;
        }
        if (!well_formed(p + kHeader, n - kHeader, count)) { ++stats_.malformed; return 0; }
        if (seq + count <= next_) { ++stats_.duplicate_packets; return 0; }

        const uint64_t before = next_;
        if (seq > next_) {  // early: something in between is missing
            note_seen(seq, now);
            if (held_.count(seq)) ++stats_.duplicate_packets;
            else if (held_.size() >= cfg_.max_held) ++stats_.dropped_early;  // will be requested
            else held_.emplace(seq, std::vector<uint8_t>(p, p + n));
            stats_.held_peak = std::max<uint64_t>(stats_.held_peak, held_.size());
            return 0;
        }
        apply(p, seq, count, deliver);
        while (!held_.empty() && held_.begin()->first <= next_) {
            const auto node = held_.extract(held_.begin());
            const uint8_t* q = node.mapped().data();
            apply(q, node.key(), itch::be16(q + 18), deliver);
        }
        seen_ = std::max(seen_, next_);
        if (gap() && next_ != before) asked_at_ = 0, gap_since_ = now;  // a new hole, if any
        return size_t(next_ - before);
    }

    // Call regularly. Says what to ask the re-request server for, if anything.
    std::optional<Request> poll(uint64_t now) {
        if (!gap() || now < gap_since_ + cfg_.reorder_wait_ns) return std::nullopt;
        if (asked_at_ != 0 && now < asked_at_ + cfg_.retry_ns) return std::nullopt;
        asked_at_ = now;
        ++stats_.requests;
        const uint64_t until = held_.empty() ? seen_ : held_.begin()->first;
        return Request{next_, uint16_t(std::min<uint64_t>(until - next_, cfg_.max_request))};
    }

    // True while messages are known to be missing: the book is behind the
    // market and nothing should be quoted from it.
    bool gap() const { return seen_ > next_; }
    // Should a trader act on this book? Not with a hole that isn't closing, and
    // not if the line has gone silent, heartbeats included.
    bool stale(uint64_t now) const {
        if (gap() && now >= gap_since_ + cfg_.stale_gap_ns) return true;
        return heard_at_ != 0 && now >= heard_at_ + cfg_.stale_quiet_ns;
    }
    bool finished() const { return end_ != 0 && next_ >= end_; }
    uint64_t next_seq() const { return next_; }
    const std::string& session() const { return session_; }
    const Stats& stats() const { return stats_; }

  private:
    static bool well_formed(const uint8_t* p, size_t n, uint16_t count) {
        for (uint16_t i = 0; i < count; ++i) {
            if (n < 2) return false;
            const size_t len = itch::be16(p);
            if (n - 2 < len) return false;
            p += 2 + len;
            n -= 2 + len;
        }
        return true;
    }
    void note_seen(uint64_t seq, uint64_t now) {
        if (seq <= seen_) return;
        if (!gap()) { ++stats_.gaps; gap_since_ = now; asked_at_ = 0; }
        seen_ = seq;
    }
    template <class Deliver>
    void apply(const uint8_t* packet, uint64_t seq, uint16_t count, Deliver&& deliver) {
        const uint8_t* p = packet + kHeader;
        for (uint16_t i = 0; i < count; ++i, ++seq) {
            const uint16_t len = itch::be16(p);
            if (seq == next_) { deliver(p + 2, size_t(len)); ++next_; ++stats_.delivered; }
            p += 2 + len;
        }
    }

    Config cfg_;
    std::string session_;
    uint64_t next_;                   // next sequence the book needs
    uint64_t seen_;                   // one past the highest sequence known to exist
    uint64_t end_ = 0;
    uint64_t gap_since_ = 0, asked_at_ = 0, heard_at_ = 0;
    std::map<uint64_t, std::vector<uint8_t>> held_;  // only touched during a gap
    Stats stats_;
};

}  // namespace lob::mold
