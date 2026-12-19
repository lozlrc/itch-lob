// Exchange simulator: queue position against hand-worked cases and against a
// brute-force walk of the real queue, latency races, fees, halts.
#include <cassert>
#include <cstdio>
#include <list>
#include <map>
#include <random>

#include "maker.hpp"
#include "sim.hpp"

using namespace lob;

struct Script {  // a strategy that does nothing on its own and records fills
    std::vector<ExchangeReport> got;
    std::vector<uint64_t> at;
    template <class S> void on_book(S&, const Top&, uint64_t) {}
    template <class S> void on_fill(S&, const ExchangeReport& r, uint64_t ts) { got.push_back(r); at.push_back(ts); }
};
constexpr uint16_t L = 5;

// Drives Market + SymbolSim the way Feed does, without byte encoding.
struct Rig {
    Market m;
    SymbolSim<Script> s;
    explicit Rig(SimConfig c) : s(L, c, Script{}) {}
    void add(uint64_t ts, uint64_t ref, uint8_t side, uint32_t sh, uint32_t px) {
        s.on_clock(m, ts);
        assert(m.add(ref, L, side, sh, px));
        s.on_added({ts, px, sh, L, side});
    }
    void cut(uint64_t ts, uint64_t ref, uint32_t sh, bool exec) {
        s.on_clock(m, ts);
        const Order* o = m.order(ref);
        assert(o);
        s.on_resting({ts, m.price_of(*o), std::min(sh, o->shares), o->seq, L, o->side, exec});
        m.reduce(ref, sh);
    }
    void tick(uint64_t ts) { s.on_clock(m, ts); }
};

static void test_queue() {
    Rig r({FillModel::Queue, 0, 0, 0, 0});
    r.add(1, 101, 0, 200, 1000);
    r.add(1, 100, 0, 100, 1000);  // LOWER ref, later arrival: still behind 101
    r.add(1, 900, 1, 500, 1001);
    const uint64_t id = r.s.send(0, 1000, 100, false, 2);
    r.tick(2);
    assert(r.s.ahead_of(id) == 300);
    r.add(3, 50, 0, 400, 1000);              // joins behind us despite its low ref
    assert(r.s.ahead_of(id) == 300);
    r.cut(4, 50, 100, false);                // cancel behind us: no progress
    assert(r.s.ahead_of(id) == 300);
    r.cut(5, 101, 200, true);                // trade at the front
    assert(r.s.ahead_of(id) == 100 && r.s.account().shares == 0);
    r.cut(6, 100, 100, false);               // cancel ahead of us
    assert(r.s.ahead_of(id) == 0 && r.s.account().shares == 0);
    r.cut(7, 50, 40, true);                  // trade reaches the order behind us
    assert(r.s.account().position == 40 && r.s.working() == 1);
    r.cut(8, 50, 200, true);
    assert(r.s.account().position == 100 && r.s.working() == 0);
    assert(r.s.account().cash == -100 * 1000);
    std::puts("queue position ..... ok");
}

static void test_touch_vs_queue() {
    for (FillModel f : {FillModel::Touch, FillModel::Queue}) {
        Rig r({f, 0, 0, 0, 0});
        r.add(1, 1, 0, 1000, 1000);
        r.s.send(0, 1000, 100, false, 2);
        r.cut(3, 1, 100, true);
        assert(r.s.account().shares == (f == FillModel::Touch ? 100u : 0u));
    }
    {   // a trade at a worse price, or an offer priced through us, fills us
        Rig r({FillModel::Queue, 0, 0, 0, 0});
        r.add(1, 1, 0, 1000, 1000);
        r.add(1, 2, 0, 1000, 999);
        r.s.send(0, 1000, 100, false, 2);
        r.cut(3, 2, 60, true);
        assert(r.s.account().position == 60);
        r.cut(4, 1, 1000, false);
        r.add(5, 3, 1, 30, 1000);
        assert(r.s.account().position == 90);
    }
    std::puts("touch vs queue ..... ok");
}

// 100 shares trade once. Two of our orders want them; only one can have them.
static void test_shared_volume() {
    Rig r({FillModel::Queue, 0, 0, 0, 0});
    r.add(1, 1, 0, 50, 1000);
    const uint64_t low = r.s.send(0, 1000, 80, false, 2), high = r.s.send(0, 1001, 80, false, 3);
    r.tick(3);
    r.add(4, 2, 1, 100, 1000);               // an offer through both
    assert(r.s.account().position == 100);   // not 160
    assert(r.s.strategy().got.empty());
    r.tick(5);
    const auto& g = r.s.strategy().got;
    assert(g.size() == 2 && g[0].id == high && g[0].shares == 80 && g[1].id == low && g[1].shares == 20);
    Rig q({FillModel::Queue, 0, 0, 0, 0});   // same price: first come, first served
    q.s.send(0, 1000, 60, false, 1); q.s.send(0, 1000, 60, false, 2);
    q.tick(2);
    q.add(3, 1, 0, 70, 1000);
    q.cut(4, 1, 70, true);
    q.tick(5);
    assert(q.s.account().position == 70 && q.s.strategy().got[0].id == 1 && q.s.strategy().got[0].shares == 60);
    std::puts("volume shared once .. ok");
}

// A quote rejected during a halt must not be remembered as live.
static void test_maker_requotes() {
    QuoteMaker::Config c;
    c.start = 0;
    Market m;
    SymbolSim<QuoteMaker> s(L, {FillModel::Queue, 10, 10, 0, 0}, QuoteMaker(c));
    m.add(1, L, 0, 100, 1000);
    m.add(2, L, 1, 100, 1010);
    s.on_book(m, 100);                       // quotes both sides...
    s.on_trading_state(false);               // ...into a halt
    s.on_clock(m, 200);
    assert(s.rejected() == 2 && s.working() == 0);
    s.on_trading_state(true);
    s.on_book(m, 300);
    s.on_clock(m, 400);
    assert(s.working() == 2);
    std::puts("requote after halt .. ok");
}

static void test_latency() {
    Rig r({FillModel::Queue, 100, 50, 0, 0});
    r.add(0, 1, 0, 200, 1000);
    const uint64_t id = r.s.send(0, 1000, 100, false, 10);  // lands at 110
    r.add(109, 2, 0, 300, 1000);                            // beats us to the queue
    r.tick(109);
    assert(r.s.working() == 0);
    r.add(111, 3, 0, 70, 1000);
    assert(r.s.working() == 1 && r.s.ahead_of(id) == 500);
    r.cut(120, 1, 200, true);
    r.cut(121, 2, 300, true);
    r.s.cancel(id, 130);                                    // lands at 230
    r.cut(229, 3, 70, true);                                // too late: we trade first
    assert(r.s.account().position == 70);
    assert(r.s.strategy().got.empty());                     // and don't know it yet
    r.tick(278); assert(r.s.strategy().got.empty());
    r.tick(279); assert(r.s.strategy().got.size() == 1 && r.s.strategy().at[0] == 279);
    assert(r.s.working() == 0);                             // rest cancelled at 230
    r.s.cancel(id, 300); r.tick(400);
    assert(r.s.late_cancels() == 1);
    std::puts("latency races ...... ok");
}

static void test_taker_fees_halt() {
    Rig r({FillModel::Queue, 0, 0, 30, 20});
    r.add(1, 1, 1, 100, 1001);
    r.add(1, 2, 1, 100, 1002);
    r.add(1, 3, 1, 100, 1003);
    r.s.send(0, 1002, 250, true, 2);  // IOC: two levels, then out of limit
    r.tick(2);
    const Account& a = r.s.account();
    assert(a.position == 200 && a.taker_fills == 2 && r.s.working() == 0);
    assert(a.cash == -(100 * 1001 + 100 * 1002) && a.fees == 200 * 30);
    r.s.send(1, 1004, 50, false, 3);
    r.tick(3);
    r.add(4, 9, 0, 50, 1004);  // a bid arrives at our offer
    assert(a.position == 150 && a.fees == 200 * 30 - 50 * 20);
    assert(a.marked(1000, 1002) == a.cash - a.fees + 150 * 1001);
    r.s.on_trading_state(false);
    r.s.send(0, 1002, 10, false, 5);
    r.tick(5);
    assert(r.s.rejected() == 1 && r.s.working() == 0);
    std::puts("taker, fees, halt .. ok");
}

// Shares ahead of us, tracked incrementally, must always equal a walk over an
// explicit FIFO that contains our own order.
static void test_queue_vs_bruteforce() {
    for (uint64_t seed = 1; seed <= 20; ++seed) {
        std::mt19937_64 rng(seed);
        Rig r({FillModel::Queue, 0, 0, 0, 0});
        std::list<std::pair<uint64_t, uint32_t>> fifo;  // (ref, shares); ref 0 = us
        uint64_t ts = 1, id = 0;
        std::vector<uint64_t> refs;
        for (int i = 0; i < 4000; ++i) {
            ++ts;
            if (i == 500) {
                id = r.s.send(0, 1000, 1'000'000, false, ts);
                r.tick(ts);
                fifo.emplace_back(0, 0);
            }
            if (fifo.size() < 3 || rng() % 100 < 45) {
                uint64_t ref;
                do ref = 1 + rng() % 1'000'000'000; while (r.m.order(ref));
                const uint32_t sh = uint32_t(1 + rng() % 500);
                r.add(ts, ref, 0, sh, 1000);
                fifo.emplace_back(ref, sh);
            } else {
                auto it = std::next(fifo.begin(), long(rng() % fifo.size()));
                if (it->first == 0) continue;
                // trades hit the front; cancels hit anyone
                const bool trade = it == fifo.begin();
                const uint32_t sh = uint32_t(1 + rng() % it->second);
                r.cut(ts, it->first, sh, trade);
                if ((it->second -= sh) == 0) fifo.erase(it);
            }
            if (id) {
                uint64_t ahead = 0;
                for (auto& [ref, sh] : fifo) { if (ref == 0) break; ahead += sh; }
                assert(r.s.ahead_of(id) == ahead);
            }
        }
    }
    std::puts("queue vs brute force ok (20 x 4000 events)");
}

int main() {
    test_queue();
    test_touch_vs_queue();
    test_shared_volume();
    test_maker_requotes();
    test_latency();
    test_taker_fees_halt();
    test_queue_vs_bruteforce();
    std::puts("ALL SIM TESTS PASSED");
    return 0;
}
