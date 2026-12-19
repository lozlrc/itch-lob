// Feed engine: read blocks from the capture, walk the [u16 len | msg] framing, dispatch
// into the book. Latency is measured by SAMPLING (default: every 64th message
// is timed individually); throughput is measured over the whole run. Sampling
// keeps the timer out of 63/64 of the hot path so the throughput number stays
// honest -- the README documents the ~2x clock_gettime overhead baked into
// each individual sample.
#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "book.hpp"
#include "itch.hpp"

namespace lob {

inline uint64_t now_ns() {
#ifdef __APPLE__
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
#endif
}

// Book-event hook. Feed is templated on a listener POLICY, not wired through
// a virtual interface: with the default NullListener every hook site is an
// `if constexpr (false)` and the compiler emits exactly the pre-hook binary --
// no pointer test, no call, no dead argument setup. That is what keeps the
// pure-book replay numbers identical whether or not a strategy is attached
// (measured: see README). A non-null listener receives, once per applied
// book-mutating message:
//
//   on_book_event(const Market&, locate, itch_timestamp_ns)
//
// i.e. a const view of the affected book (query top(locate)/depth() for the
// touched side/levels) AFTER the event was applied. R/system/trade messages
// don't fire it. If a reduce/delete referenced an unknown order the book is
// unchanged but the hook still fires; on the real day that path never runs
// (0 anomalies), and listeners must treat the book as state, not as a diff.
struct NullListener {};

// Optional finer-grained hooks, detected at compile time. A listener that
// declares them gets called; one that doesn't pays nothing, not even a branch.
//
//   on_before_add(const Market&, locate, ts)  before an order joins the book
//   on_resting(const Market&, Resting)    before a resting order shrinks/leaves
//   on_added(const Market&, Added)        after an order joins the book
//   on_trading_state(locate, trading)     halt / resume
struct Resting {
    uint64_t ts;
    uint32_t price, shares, seq;  // seq: the resting order's arrival number
    uint16_t locate;
    uint8_t side;
    bool executed;                // traded, as opposed to cancelled/replaced
};
struct Added {
    uint64_t ts;
    uint32_t price, shares;
    uint16_t locate;
    uint8_t side;
};

template <class Listener = NullListener>
class Feed {
  public:
    static constexpr bool kHooked = !std::is_same_v<Listener, NullListener>;
    static constexpr bool kBeforeAdd = requires(Listener& l, const Market& m) {
        l.on_before_add(m, uint16_t{}, uint64_t{});
    };
    static constexpr bool kResting =
        requires(Listener& l, const Market& m) { l.on_resting(m, Resting{}); };
    static constexpr bool kAdded =
        requires(Listener& l, const Market& m) { l.on_added(m, Added{}); };
    static constexpr bool kState =
        requires(Listener& l) { l.on_trading_state(uint16_t{}, true); };

    Feed() : loc2sym_(1 << 16) {}
    explicit Feed(Listener& l) : loc2sym_(1 << 16), listener_(&l) {}

    // Late binding for wiring cycles: a listener chain usually ends at a
    // MatchingEngine that reads THIS feed's market, so it can only be
    // constructed after the feed. Bind it here before replaying.
    void set_listener(Listener& l) { listener_ = &l; }

    // Warm the order slots and, for adds, the symbol's side vectors.
    // This only touches memory. The handler still applies events in order.
    inline void prefetch(const uint8_t* m, size_t len) const {
        using namespace itch;
        if (len == 0 || len < min_len(m[0])) return;
        switch (m[0]) {
            case AddOrder:
            case AddOrderMPID:
                mkt.prefetch_order(be64(m + off::a_ref));
                mkt.prefetch_book(be16(m + off::locate));
                break;
            case Executed:
            case ExecutedPx:
            case Cancel:
            case Delete:
                mkt.prefetch_order(be64(m + off::e_ref));
                break;
            case Replace:
                mkt.prefetch_order(be64(m + off::u_orig));
                mkt.prefetch_order(be64(m + off::u_new));
                break;
            default:
                break;
        }
    }

    // Apply one message of `len` bytes. Messages too short for their type are
    // counted and skipped, so nothing past m[len - 1] is ever read.
    inline void handle(const uint8_t* m, size_t len) {
        using namespace itch;
        if (len == 0 || len < min_len(m[0])) [[unlikely]] {
            ++stat_malformed;
            return;
        }
        const uint8_t t = m[0];
        ++cnt[t];
        switch (t) {
            case AddOrder:
            case AddOrderMPID: {
                const uint8_t side = m[off::a_side];
                if (side != 'B' && side != 'S') [[unlikely]] {
                    ++mkt.stat_bad_order;
                    break;
                }
                if constexpr (kBeforeAdd)
                    listener_->on_before_add(mkt, be16(m + off::locate),
                                             be48(m + off::timestamp));
                if (mkt.add(be64(m + off::a_ref), be16(m + off::locate),
                            side == 'B' ? 0 : 1, be32(m + off::a_shares),
                            be32(m + off::a_price))) {
                    added(m, side == 'B' ? 0 : 1, be32(m + off::a_price),
                          be32(m + off::a_shares));
                    hook(m);
                }
                break;
            }
            case Executed:
            case ExecutedPx:  // prints at another price; BOOK impact is identical
            case Cancel:
                resting(m, be64(m + off::e_ref), be32(m + off::e_shares), t != Cancel);
                mkt.reduce(be64(m + off::e_ref), be32(m + off::e_shares));
                hook(m);
                break;
            case Delete:
                resting(m, be64(m + off::d_ref), ~0u, false);
                mkt.remove(be64(m + off::d_ref));
                hook(m);
                break;
            case Replace: {
                uint8_t side = 0;
                if constexpr (kAdded)
                    if (const Order* o = mkt.order(be64(m + off::u_orig))) side = o->side;
                resting(m, be64(m + off::u_orig), ~0u, false);
                const uint64_t before = mkt.stat_replaces;
                mkt.replace(be64(m + off::u_orig), be64(m + off::u_new),
                            be32(m + off::u_shares), be32(m + off::u_price));
                if (mkt.stat_replaces != before)
                    added(m, side, be32(m + off::u_price), be32(m + off::u_shares));
                hook(m);
                break;
            }
            case TradingAction:
                if constexpr (kState)
                    listener_->on_trading_state(be16(m + off::locate),
                                                m[off::h_state] == 'T');
                break;
            case StockDir: {
                uint16_t loc = be16(m + off::locate);
                std::string sym(reinterpret_cast<const char*>(m + off::r_stock), 8);
                sym.erase(sym.find_last_not_of(' ') + 1);
                loc2sym_[loc] = sym;
                sym2loc_[sym] = loc;
                break;
            }
            default:
                break;  // counted, not book-relevant
        }
    }

    int locate_of(const std::string& sym) const {
        auto it = sym2loc_.find(sym);
        return it == sym2loc_.end() ? -1 : int(it->second);
    }
    const std::string& sym_of(uint16_t loc) const { return loc2sym_[loc]; }

    // Everything wrong with the input or the book. 0 on a clean day.
    uint64_t anomalies() const { return stat_malformed + mkt.anomalies(); }

    Market mkt;
    uint64_t cnt[256] = {};
    uint64_t stat_malformed = 0;

  private:
    inline void resting(const uint8_t* m, uint64_t ref, uint32_t shares, bool executed) {
        if constexpr (kResting) {
            const Order* o = mkt.order(ref);
            if (!o) return;
            listener_->on_resting(
                mkt, Resting{itch::be48(m + itch::off::timestamp), mkt.price_of(*o),
                             shares < o->shares ? shares : o->shares, o->seq, o->locate,
                             o->side, executed});
        }
    }
    inline void added(const uint8_t* m, uint8_t side, uint32_t price, uint32_t shares) {
        if constexpr (kAdded)
            listener_->on_added(mkt, Added{itch::be48(m + itch::off::timestamp), price,
                                           shares, itch::be16(m + itch::off::locate), side});
    }
    inline void hook(const uint8_t* m) {
        if constexpr (kHooked) {
            if (listener_)  // one predicted branch; only in hooked builds
                listener_->on_book_event(mkt, itch::be16(m + itch::off::locate),
                                         itch::be48(m + itch::off::timestamp));
        }
    }

    std::vector<std::string> loc2sym_;
    std::unordered_map<std::string, uint16_t> sym2loc_;
    Listener* listener_ = nullptr;
};

// Walks the same framing as the replay loop, a fixed number of messages in
// front of it, issuing prefetches. A live handler can only look as far ahead
// as the packet in hand (MoldUDP64 carries several messages per packet), so
// the gain measured on a file is the upper end of what a live feed would see.
template <class F>
class Lookahead {
  public:
    Lookahead(const F& feed, const uint8_t* p, const uint8_t* end, unsigned depth)
        : feed_(feed), p_(p), end_(end), on_(depth > 0) {
        for (unsigned i = 0; i < depth; ++i) step();
    }
    inline void step() {
        if (!on_ || end_ - p_ < 2) return;
        const uint16_t len = itch::be16(p_);
        if (end_ - p_ - 2 < len) { on_ = false; return; }
        feed_.prefetch(p_ + 2, len);
        p_ += 2 + len;
    }

  private:
    const F& feed_;
    const uint8_t* p_;
    const uint8_t* end_;
    bool on_;
};
inline constexpr unsigned kDefaultLookahead = 8;

struct RunResult {
    uint64_t msgs = 0;
    uint64_t bytes = 0;
    double wall_s = 0.0;
    bool truncated = false;
    std::vector<uint32_t> lat_ns;  // sampled per-message dispatch times

    double mmps() const { return msgs / wall_s / 1e6; }
    double gbps() const { return bytes / wall_s / 1e9; }
    uint32_t pct(double q) const {
        if (lat_ns.empty()) return 0;
        size_t i = size_t(q * double(lat_ns.size() - 1));
        return lat_ns[i];
    }
};

// Single-threaded file replays share this loop. Time the reads as part of
// throughput and let each driver time dispatch in its sample callback.
// Lookahead stops at the end of each block. The largest incomplete frame
// is a two-byte length plus one byte less than a full uint16_t payload.
template <class Result, class F, class Sample>
inline void replay_blocks(Result& r, const std::string& path, F& feed, uint64_t limit,
                          uint64_t sample_every, unsigned lookahead, Sample sample) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) { std::perror("open"); return; }
    constexpr size_t block = 1u << 20;
    auto buf = std::make_unique_for_overwrite<uint8_t[]>(block + 65536);
    size_t carry = 0;
    const uint64_t mask = sample_every - 1;
    const uint64_t t_start = now_ns();
    while (r.msgs < limit) {
        const ssize_t n = ::read(fd, buf.get() + carry, block);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (n < 0) std::perror("read");
            r.truncated = n < 0 || carry != 0;
            break;
        }
        const uint8_t* p = buf.get();
        const uint8_t* end = p + carry + n;
        Lookahead<F> ahead(feed, p, end, lookahead);
        while (end - p >= 2 && r.msgs < limit) {
            ahead.step();
            const uint16_t len = itch::be16(p);
            if (end - p - 2 < len) break;  // carry the prefix and payload together
            p += 2;
            if (sample_every && (r.msgs & mask) == 0)
                sample(p, len);
            else
                feed.handle(p, len);
            p += len;
            ++r.msgs;
        }
        r.bytes += p - buf.get();
        if (r.msgs == limit) break;
        carry = size_t(end - p);
        if (carry) std::memmove(buf.get(), p, carry);
    }
    r.wall_s = double(now_ns() - t_start) / 1e9;
    ::close(fd);
}

// sample_every must be a power of two (0 disables sampling).
template <class F>
inline RunResult run_file(const std::string& path, F& feed, uint64_t limit,
                          uint64_t sample_every,
                          unsigned lookahead = kDefaultLookahead) {
    RunResult r;
    if (sample_every) r.lat_ns.reserve(limit == ~0ull ? (1u << 23) : limit / sample_every + 1);
    replay_blocks(r, path, feed, limit, sample_every, lookahead, [&](const uint8_t* p, size_t len) {
        const uint64_t t0 = now_ns();
        feed.handle(p, len);
        r.lat_ns.push_back(uint32_t(now_ns() - t0));
    });
    std::sort(r.lat_ns.begin(), r.lat_ns.end());
    return r;
}

}  // namespace lob
