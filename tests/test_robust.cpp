// Hostile-input and model-based tests for the feed + book.
//
//   * directed cases: zero refs, duplicate refs, short messages, bad sides
//   * random streams of valid AND corrupted messages, replayed into both the
//     real book and a deliberately naive std::map reference with the same
//     acceptance rules; best prices, sizes and order counts must agree after
//     every single message
//
// Each message sits in its own exactly-sized heap buffer, so under ASan a read
// one byte past the end fails the test.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <vector>

#include "cli.hpp"
#include "engine.hpp"
#include "ring.hpp"

using Bytes = std::vector<uint8_t>;

static void put(Bytes& b, size_t at, uint64_t v, int n) {
    for (int i = n - 1; i >= 0; --i) { b[at + size_t(i)] = uint8_t(v); v >>= 8; }
}
static uint64_t get(const Bytes& b, size_t at, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; ++i) v = v << 8 | b[at + size_t(i)];
    return v;
}
static Bytes add(uint64_t ref, uint16_t loc, char side, uint32_t sh, uint32_t px,
                 bool mpid = false) {
    Bytes b(mpid ? 40 : 36, 0);
    b[0] = mpid ? 'F' : 'A';
    put(b, 1, loc, 2); put(b, 11, ref, 8); b[19] = uint8_t(side);
    put(b, 20, sh, 4); put(b, 32, px, 4);
    return b;
}
static Bytes reduce(char type, uint64_t ref, uint16_t loc, uint32_t sh) {
    Bytes b(type == 'E' ? 31 : type == 'C' ? 36 : 23, 0);
    b[0] = uint8_t(type); put(b, 1, loc, 2); put(b, 11, ref, 8); put(b, 19, sh, 4);
    return b;
}
static Bytes del(uint64_t ref, uint16_t loc) {
    Bytes b(19, 0);
    b[0] = 'D'; put(b, 1, loc, 2); put(b, 11, ref, 8);
    return b;
}
static Bytes repl(uint64_t orig, uint64_t nref, uint16_t loc, uint32_t sh, uint32_t px) {
    Bytes b(35, 0);
    b[0] = 'U'; put(b, 1, loc, 2); put(b, 11, orig, 8); put(b, 19, nref, 8);
    put(b, 27, sh, 4); put(b, 31, px, 4);
    return b;
}

template <class F>
static void feed_exact(F& f, const Bytes& b) {
    std::unique_ptr<uint8_t[]> p(new uint8_t[b.size()]);
    if (!b.empty()) std::memcpy(p.get(), b.data(), b.size());
    f.handle(p.get(), b.size());
}

// Reference book: ordered maps, one branch per rule, no cleverness.
struct RefBook {
    struct O { uint16_t loc; int side; uint32_t sh, px; };
    std::map<uint64_t, O> orders;
    std::map<std::pair<uint16_t, int>, std::map<uint32_t, uint64_t>> levels;

    bool add(uint64_t ref, uint16_t loc, int side, uint32_t sh, uint32_t px) {
        if (!ref || !sh || !px || orders.count(ref)) return false;
        orders[ref] = {loc, side, sh, px};
        levels[{loc, side}][px] += sh;
        return true;
    }
    void take(uint64_t ref, uint64_t sh) {
        auto it = orders.find(ref);
        if (it == orders.end()) return;
        O& o = it->second;
        const uint32_t d = sh < o.sh ? uint32_t(sh) : o.sh;
        auto& side = levels[{o.loc, o.side}];
        if ((side[o.px] -= d) == 0) side.erase(o.px);
        if ((o.sh -= d) == 0) orders.erase(it);
    }
    void apply(const Bytes& b) {
        if (b.empty() || b.size() < itch::min_len(b[0])) return;
        const uint16_t loc = b.size() >= 3 ? uint16_t(get(b, 1, 2)) : 0;
        switch (b[0]) {
            case 'A': case 'F':
                if (b[19] == 'B' || b[19] == 'S')
                    add(get(b, 11, 8), loc, b[19] == 'S', uint32_t(get(b, 20, 4)),
                        uint32_t(get(b, 32, 4)));
                break;
            case 'E': case 'C': case 'X': take(get(b, 11, 8), get(b, 19, 4)); break;
            case 'D': take(get(b, 11, 8), ~0ull); break;
            case 'U': {
                auto it = orders.find(get(b, 11, 8));
                if (it == orders.end()) break;
                const O o = it->second;
                take(it->first, ~0ull);
                add(get(b, 19, 8), o.loc, o.side, uint32_t(get(b, 27, 4)),
                    uint32_t(get(b, 31, 4)));
                break;
            }
            default: break;
        }
    }
    lob::Top top(uint16_t loc) {
        lob::Top t;
        auto& bids = levels[{loc, 0}];
        auto& asks = levels[{loc, 1}];
        if (!bids.empty()) { t.bid_px = bids.rbegin()->first; t.bid_qty = bids.rbegin()->second; }
        if (!asks.empty()) { t.ask_px = asks.begin()->first; t.ask_qty = asks.begin()->second; }
        return t;
    }
    size_t level_count() const {
        size_t n = 0;
        for (auto& [k, v] : levels) n += v.size();
        return n;
    }
};

static void test_directed() {
    {   // ref 0 must miss, not match an empty hash slot
        lob::Feed f;
        feed_exact(f, del(0, 1));
        feed_exact(f, reduce('E', 0, 1, 10));
        assert(f.mkt.stat_unknown_ref == 2 && f.mkt.live_orders() == 0);
        feed_exact(f, add(0, 1, 'B', 100, 10000));
        assert(f.mkt.stat_bad_order == 1 && f.mkt.live_orders() == 0);
    }
    {   // a duplicate ref is refused and counted; no ghost level survives
        lob::Feed f;
        feed_exact(f, add(5, 1, 'B', 100, 10000));
        feed_exact(f, add(5, 1, 'B', 100, 20000));
        assert(f.mkt.stat_dup_ref == 1 && f.mkt.top(1).bid_px == 10000);
        feed_exact(f, del(5, 1));
        assert(f.mkt.live_orders() == 0 && f.mkt.live_levels() == 0);
    }
    {   // every type, every truncated length: counted, never decoded
        lob::Feed f;
        uint64_t want = 0;
        for (uint8_t t : {'A', 'F', 'E', 'C', 'X', 'D', 'U', 'R'})
            for (size_t n = 1; n < itch::min_len(t); ++n, ++want)
                feed_exact(f, [&] { Bytes b(n, 1); b[0] = t; return b; }());
        feed_exact(f, {});
        assert(f.stat_malformed == want + 1 && f.mkt.live_orders() == 0);
    }
    {   // unknown side byte
        lob::Feed f;
        feed_exact(f, add(7, 1, '?', 100, 10000));
        assert(f.mkt.stat_bad_order == 1 && f.anomalies() == 1);
    }
    std::puts("directed ........... ok");
}

static void test_random(uint64_t seed, double corrupt) {
    std::mt19937_64 rng(seed);
    auto pick = [&](uint64_t n) { return rng() % n; };
    lob::Feed f;
    RefBook ref;
    uint64_t next = 1;
    for (int i = 0; i < 60000; ++i) {
        const uint16_t loc = uint16_t(1 + pick(3));
        const uint64_t live = next > 1 ? 1 + pick(next) : 1;  // sometimes dead or future
        const uint32_t px = uint32_t(9990 + pick(20)), sh = uint32_t(1 + pick(300));
        Bytes b;
        switch (pick(8)) {
            case 0: case 1: case 2:
                b = add(next++, loc, pick(2) ? 'B' : 'S', sh, px, pick(4) == 0); break;
            case 3: b = reduce('E', live, loc, sh); break;
            case 4: b = reduce(pick(2) ? 'C' : 'X', live, loc, sh); break;
            case 5: case 6: b = del(live, loc); break;
            default: b = repl(live, next++, loc, sh, px);
        }
        if (double(pick(1000000)) < corrupt * 1e6) {
            switch (pick(4)) {
                case 0: b.resize(pick(b.size() + 1)); break;             // truncate
                case 1: b[pick(b.size())] ^= uint8_t(1u << pick(8)); break;  // flip a bit
                case 2: b[0] = uint8_t(pick(256)); break;                // wrong type
                default: for (int k = 0; k < 8 && b.size() > 18; ++k) b[11 + size_t(k)] = 0;
            }
        }
        feed_exact(f, b);
        ref.apply(b);
        for (uint16_t l = 1; l <= 3; ++l) {
            const lob::Top a = f.mkt.top(l), e = ref.top(l);
            assert(a.bid_px == e.bid_px && a.bid_qty == e.bid_qty);
            assert(a.ask_px == e.ask_px && a.ask_qty == e.ask_qty);
        }
        assert(f.mkt.live_orders() == ref.orders.size());
    }
    assert(f.mkt.live_levels() == ref.level_count());
    assert(f.mkt.stat_zombie_level == 0);
    if (corrupt > 0) assert(f.stat_malformed > 0);
}

static void test_cli() {
    uint32_t u = 7;
    for (const char* bad : {"", "junk", "-1", "4294967297", "10x", " 5", "1.5"})
        assert(!lob::cli::parse_int(bad, u) && u == 7);
    assert(lob::cli::parse_int("4294967295", u) && u == 4294967295u);
    double d = 1;
    for (const char* bad : {"", "nan", "inf", "0.6x", "junk", "1e999"})
        assert(!lob::cli::parse_finite(bad, d) && d == 1);
    assert(lob::cli::parse_finite("0.60", d) && d == 0.60);
    std::puts("cli ................ ok");
}

int main() {
    static_assert(lob::kCacheLine >= 128);
    test_directed();
    for (uint64_t s = 1; s <= 6; ++s) test_random(s, 0.0);
    std::puts("random valid ....... ok (6 x 60K messages vs reference book)");
    for (uint64_t s = 1; s <= 12; ++s) test_random(100 + s, 0.05);
    std::puts("random corrupted ... ok (12 x 60K messages vs reference book)");
    test_cli();
    std::puts("ALL ROBUSTNESS TESTS PASSED");
    return 0;
}
