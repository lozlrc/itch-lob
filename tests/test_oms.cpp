// OUCH layouts, the order manager's limits and kill switch, and the whole
// order path under latency: the exchange's view and ours must agree, and the
// position limit must hold no matter how orders, cancels and fills cross.
#include <cassert>
#include <cstdio>
#include <memory>
#include <random>

#include "gateway.hpp"
#include "maker.hpp"

using namespace lob;

static void test_ouch() {
    const ouch::Enter o{42, 1, 300, 1234500, ouch::kMarketHours, {'A', 'A', 'P', 'L', ' ', ' ', ' ', ' '}, 'Y'};
    const auto b = ouch::encode(o);
    // spot-check against the spec's offset table
    assert(b.size() == 49 && b[0] == 'O' && b[15] == 'S' && b[40] == 'Y' && b[47] == 'N');
    assert(std::memcmp(&b[1], "00000000000042", 14) == 0 && std::memcmp(&b[20], "AAPL    ", 8) == 0);
    assert(itch::be32(&b[16]) == 300 && itch::be32(&b[28]) == 1234500 && itch::be32(&b[32]) == 0x1869E);
    const auto back = ouch::decode_enter(b.data(), b.size());
    assert(back && back->id == 42 && back->side == 1 && back->shares == 300 && back->price == 1234500);
    for (size_t n = 0; n < b.size(); ++n) assert(!ouch::decode_enter(b.data(), n));
    auto bad = b; mold::put_be(&bad[16], 1'000'000, 4);
    assert(!ouch::decode_enter(bad.data(), bad.size()));     // spec: less than 1,000,000
    bad = b; bad[3] = 'x';
    assert(!ouch::decode_enter(bad.data(), bad.size()));
    const auto x = ouch::encode_cancel(42);
    assert(x.size() == 19 && x[0] == 'X' && itch::be32(&x[15]) == 0 && *ouch::decode_cancel(x.data(), 19) == 42);
    const std::pair<char, size_t> sizes[] = {{'A', 66}, {'E', 40}, {'C', 28}, {'J', 24}};
    for (auto [t, size] : sizes) {
        const auto r = ouch::encode(ouch::Reply{t, 34'200'000'000'123ull, 7, 100, 5000, 'R'}, 99);
        assert(r.size == size);
        const auto d = ouch::decode_reply(r.data.data(), r.size);
        assert(d && d->type == t && d->id == 7 && d->ts == 34'200'000'000'123ull);
        if (t == 'E') assert(d->shares == 100 && d->price == 5000 && d->detail == 'R' && itch::be64(&r.data[32]) == 99);
        for (size_t n = 0; n < size; ++n) assert(!ouch::decode_reply(r.data.data(), n));
    }
    std::puts("ouch layouts ....... ok");
}

static void test_limits() {
    OmsLimits l;
    l.max_order_shares = 500; l.max_position = 1000; l.max_open_orders = 3;
    l.collar_bps = 100; l.max_orders_per_second = 4; l.max_rejects = 2;
    OrderManager m(l);
    uint64_t id = 0;
    auto buy = [&](uint32_t sh, uint32_t px = 10000, uint64_t now = 0) { return m.submit(0, px, sh, 10000, 10100, now, id); };
    assert(buy(501) == Refusal::OrderSize && buy(0) == Refusal::OrderSize);
    assert(buy(500) == Refusal::None && id == 1);
    assert(buy(400) == Refusal::None);
    assert(buy(200) == Refusal::Position);            // 900 already open, none filled
    assert(m.request_cancel(1) && !m.request_cancel(1));
    assert(buy(200) == Refusal::Position);            // cancel not confirmed: still counts
    m.on_executed(1, 300, 10000);                     // and indeed it fills first
    assert(m.position() == 300 && m.open_shares(0) == 600);
    m.on_canceled(1, 200);
    assert(m.open_shares(0) == 400 && m.open_orders() == 1);
    assert(buy(300) == Refusal::None && m.open_orders() == 2);
    assert(m.submit(1, 10100, 500, 10000, 10100, 0, id) == Refusal::None);  // selling reduces risk
    assert(m.submit(1, 10100, 100, 10000, 10100, 0, id) == Refusal::OpenOrders);
    m.on_canceled(3, 300); m.on_canceled(2, 400); m.on_canceled(4, 500);
    assert(m.open_orders() == 0 && m.open_shares(0) == 0 && m.open_shares(1) == 0);
    assert(buy(100) == Refusal::Rate && buy(100, 10000, 1'000'000'000) == Refusal::None);
    assert(buy(100, 10300, 1'000'000'000) == Refusal::Collar);  // > 1% through the offer
    assert(m.submit(1, 9000, 100, 10000, 10100, 1'000'000'000, id) == Refusal::Collar);

    m.set_stale(true);
    assert(buy(1, 10000, 2'000'000'000) == Refusal::StaleFeed && m.must_cancel_all());
    m.set_stale(false);
    m.on_rejected(5);
    assert(m.killed() == KillReason::None && m.open_orders() == 0);
    assert(buy(100, 10000, 3'000'000'000) == Refusal::None);
    m.on_rejected(6);
    assert(m.killed() == KillReason::Rejects && buy(1, 10000, 4'000'000'000) == Refusal::Killed);
    m.reset();
    assert(buy(1, 10000, 4'000'000'000) == Refusal::None);
    m.on_executed(999, 1, 1);                         // a fill we can't explain
    assert(m.killed() == KillReason::UnknownReply && m.unknown_replies() == 1);
    int cancels = 0;
    m.cancel_all([&](uint64_t) { ++cancels; });
    m.cancel_all([&](uint64_t) { ++cancels; });
    assert(cancels == 1);                             // asked once, not repeatedly
    std::puts("limits, kill switch  ok");
}

// Sends random orders and cancels as fast as it can; knows no limits.
struct Wild {
    std::shared_ptr<std::mt19937_64> rng;
    std::vector<uint64_t> ids;
    template <class S> void on_book(S& s, const Top& t, uint64_t ts) {
        if (!t.bid_px || !t.ask_px) return;
        auto& r = *rng;
        for (int k = 0; k < 2; ++k) {
            const uint8_t side = uint8_t(r() % 2);
            const uint32_t px = uint32_t((side ? t.ask_px : t.bid_px) + r() % 5 - 2);
            if (uint64_t id = s.send(side, px, uint32_t(1 + r() % 200), r() % 4 == 0, ts)) ids.push_back(id);
            if (!ids.empty() && r() % 2) s.cancel(ids[r() % ids.size()], ts);
        }
    }
    template <class S> void on_fill(S&, const ExchangeReport&, uint64_t) {}
};

static void test_order_path() {
    uint64_t fills = 0, blocked = 0;
    for (uint64_t seed = 1; seed <= 30; ++seed) {
        auto rng = std::make_shared<std::mt19937_64>(seed);
        auto& r = *rng;
        OmsLimits l;
        l.max_position = 500; l.max_open_orders = 50; l.max_orders_per_second = ~0u;
        SimConfig c{FillModel::Queue, r() % 2000, r() % 2000, 30, 20};
        Market m;
        SymbolSim<Gateway<Wild>> s(1, c, Gateway<Wild>(Wild{rng, {}}, "TEST", l));
        std::vector<uint64_t> live;
        uint64_t ts = 1, ref = 1;
        for (int i = 0; i < 6000; ++i) {
            ts += 1 + r() % 300;
            s.on_clock(m, ts);
            if (live.size() < 20 || r() % 2) {
                const uint8_t side = uint8_t(r() % 2);
                const uint32_t px = uint32_t(side ? 10001 + r() % 5 : 9996 + r() % 5), sh = uint32_t(1 + r() % 300);
                m.add(ref, 1, side, sh, px);
                s.on_added({ts, px, sh, 1, side});
                live.push_back(ref++);
            } else {
                const size_t k = r() % live.size();
                const Order* o = m.order(live[k]);
                const uint32_t sh = uint32_t(1 + r() % o->shares);
                s.on_resting({ts, m.price_of(*o), sh, o->seq, 1, o->side, r() % 2 == 0});
                m.reduce(live[k], sh);
                if (!m.order(live[k])) { live[k] = live.back(); live.pop_back(); }
            }
            s.on_book(m, ts);
            // the exchange's own count, not ours, must respect our limit
            assert(s.account().position <= 500 && s.account().position >= -500);
        }
        OrderManager& oms = s.strategy().oms();
        assert(oms.killed() == KillReason::None && oms.unknown_replies() == 0);
        fills += s.account().maker_fills + s.account().taker_fills;
        blocked += oms.refused(Refusal::Position);

        oms.trip(KillReason::Manual);
        const uint64_t sent = oms.sent();
        for (int i = 0; i < 50; ++i) { ts += 1000; s.on_clock(m, ts); s.on_book(m, ts); }
        s.on_clock(m, ts + 10'000);
        assert(oms.sent() == sent && s.working() == 0);           // silent, and nothing left resting
        assert(oms.open_orders() == 0 && oms.open_shares(0) == 0 && oms.open_shares(1) == 0);
        assert(oms.position() == s.account().position);           // both sides agree
    }
    assert(fills > 1000 && blocked > 1000);
    std::printf("order path ......... ok (30 runs, %llu fills, %llu orders stopped by the position limit)\n",
                (unsigned long long)fills, (unsigned long long)blocked);
}

// Feed goes stale with no further book updates: quotes must still come out, and
// come back once it recovers.
static void test_stale_feed() {
    QuoteMaker::Config c;
    c.start = 0;
    Market m;
    OmsLimits l;
    SymbolSim<Gateway<QuoteMaker>> s(1, {FillModel::Queue, 10, 10, 0, 0}, Gateway<QuoteMaker>(QuoteMaker(c), "TEST", l));
    m.add(1, 1, 0, 100, 10000);
    m.add(2, 1, 1, 100, 10010);
    s.on_book(m, 100);
    s.on_clock(m, 150);
    assert(s.working() == 2);
    s.on_feed_stale(true, 200);
    s.on_clock(m, 250);
    OrderManager& oms = s.strategy().oms();
    assert(s.working() == 0 && oms.open_orders() == 0);
    const uint64_t sent = oms.sent();
    s.on_book(m, 300);
    assert(oms.sent() == sent && oms.refused(Refusal::StaleFeed) == 2);
    s.on_feed_stale(false, 400);
    s.on_book(m, 410);
    s.on_clock(m, 450);
    assert(s.working() == 2 && oms.killed() == KillReason::None);
    std::puts("stale feed ......... ok");
}

// Closing out must work with the order-size limit in force.
static void test_flat_by_close() {
    QuoteMaker::Config c;
    c.start = 0; c.stop = 1'000; c.flat = 2'000;
    Market m;
    OmsLimits l;
    l.max_order_shares = 100; l.max_position = 300;
    SymbolSim<Gateway<QuoteMaker>> s(1, {FillModel::Queue, 1, 1, 0, 0}, Gateway<QuoteMaker>(QuoteMaker(c), "TEST", l));
    m.add(1, 1, 0, 1000, 10000);
    m.add(2, 1, 1, 1000, 10010);
    uint64_t ts = 10;
    for (int i = 0; i < 3; ++i, ts += 10) {   // three sellers hit our bid
        s.on_book(m, ts);
        s.on_clock(m, ts + 2);
        s.on_added({ts + 2, 10000, 100, 1, 1});
        s.on_clock(m, ts + 5);
    }
    assert(s.account().position == 300);
    for (ts = 2'000; ts < 10'000'000'000; ts += 500'000'000) { s.on_clock(m, ts); s.on_book(m, ts); }
    assert(s.account().position == 0 && s.working() == 0);
    assert(s.strategy().oms().refused(Refusal::OrderSize) == 0);
    std::puts("flat by the close .. ok");
}

int main() {
    test_ouch();
    test_limits();
    test_stale_feed();
    test_flat_by_close();
    test_order_path();
    std::puts("ALL ORDER TESTS PASSED");
    return 0;
}
