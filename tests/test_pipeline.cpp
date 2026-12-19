// Unit tests for the strategy/exec layer, plus the full tick-to-trade chain
// driven through Feed's book-event hook with hand-built ITCH bytes. Built with
// ASan+UBSan (make test). Style matches test_book.cpp: plain asserts, tiny
// collectors, no framework.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "engine.hpp"
#include "exec.hpp"
#include "hist.hpp"
#include "signal.hpp"

using lob::Action;

// ---- collectors (static-dispatch test doubles) -----------------------------
struct SignalCollector {
    std::vector<lob::Signal> got;
    void on_signal(const lob::Signal& s) { got.push_back(s); }
};
struct IntentCollector {
    std::vector<lob::OrderIntent> got;
    void on_intent(const lob::OrderIntent& i) { got.push_back(i); }
};
struct OrderCollector {
    std::vector<lob::SimOrder> got;
    void on_order(const lob::SimOrder& o) { got.push_back(o); }
};
struct RecordingFills {  // FillBook (positions) + the raw fills for asserts
    lob::FillBook book;
    std::vector<lob::Fill> got;
    void on_fill(const lob::Fill& f) {
        book.on_fill(f);
        got.push_back(f);
    }
};

// ---- big-endian writers + ITCH message builders (as in test_book.cpp) ------
static void wbe16(uint8_t* p, uint16_t v) { v = __builtin_bswap16(v); std::memcpy(p, &v, 2); }
static void wbe32(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); std::memcpy(p, &v, 4); }
static void wbe48(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 6; ++i) p[i] = uint8_t(v >> (8 * (5 - i)));
}
static void wbe64(uint8_t* p, uint64_t v) { v = __builtin_bswap64(v); std::memcpy(p, &v, 8); }

static std::vector<uint8_t> msg_A(uint64_t ref, uint16_t locate, char side,
                                  uint32_t shares, uint32_t price, uint64_t ts = 0) {
    std::vector<uint8_t> m(36, 0);
    m[0] = 'A'; wbe16(&m[1], locate); wbe48(&m[5], ts); wbe64(&m[11], ref);
    m[19] = uint8_t(side); wbe32(&m[20], shares);
    std::memset(&m[24], ' ', 8); wbe32(&m[32], price);
    return m;
}
static std::vector<uint8_t> msg_D(uint64_t ref, uint16_t locate, uint64_t ts = 0) {
    std::vector<uint8_t> m(19, 0);
    m[0] = 'D'; wbe16(&m[1], locate); wbe48(&m[5], ts); wbe64(&m[11], ref);
    return m;
}

// ---- imbalance node ---------------------------------------------------------
template <class F>
static void push(F& feed, const std::vector<uint8_t>& m) {
    feed.handle(m.data(), m.size());
}

static void test_imbalance() {
    lob::Market mkt;
    SignalCollector out;
    lob::ImbalanceNode<SignalCollector> node(42, out);

    // one side empty: no signal
    mkt.add(1, 42, 0, 100, 1500000);
    node.on_book_event(mkt, 42, 10);
    assert(out.got.empty());

    // both sides: (300-100)/400 = +0.5, prices/qtys forwarded
    mkt.add(2, 42, 0, 200, 1500000);
    mkt.add(3, 42, 1, 100, 1501000);
    node.on_book_event(mkt, 42, 20);
    assert(out.got.size() == 1);
    assert(out.got[0].imbalance == 0.5);
    assert(out.got[0].locate == 42 && out.got[0].ts == 20);
    assert(out.got[0].bid_px == 1500000 && out.got[0].ask_px == 1501000);
    assert(out.got[0].bid_qty == 300 && out.got[0].ask_qty == 100);

    // events for another locate are ignored when targeted
    mkt.add(4, 7, 0, 50, 900000);
    mkt.add(5, 7, 1, 50, 901000);
    node.on_book_event(mkt, 7, 30);
    assert(out.got.size() == 1);

    // kAll follows every locate
    lob::ImbalanceNode<SignalCollector> all(lob::ImbalanceNode<SignalCollector>::kAll, out);
    all.on_book_event(mkt, 7, 40);
    assert(out.got.size() == 2 && out.got[1].locate == 7);
    assert(out.got[1].imbalance == 0.0);
    std::puts("imbalance .......... ok");
}

// ---- threshold generator ----------------------------------------------------
static void test_threshold() {
    IntentCollector out;
    lob::ThresholdOrderGenerator<IntentCollector> gen(0.30, 25, out);

    auto sig = [](double imb) {
        return lob::Signal{42, 100, imb, 1500000, 1501000, 0, 0};
    };
    gen.on_signal(sig(0.10));   // deadband
    gen.on_signal(sig(-0.29));  // deadband
    assert(out.got.empty());

    gen.on_signal(sig(0.31));  // buy, aggressive -> priced at the ask
    assert(out.got.size() == 1);
    assert(out.got[0].action == Action::Buy);
    assert(out.got[0].price == 1501000 && out.got[0].shares == 25);
    assert(out.got[0].signal == 0.31);

    gen.on_signal(sig(-0.31));  // sell -> priced at the bid
    assert(out.got.size() == 2);
    assert(out.got[1].action == Action::Sell);
    assert(out.got[1].price == 1500000);

    IntentCollector mid_out;
    lob::ThresholdOrderGenerator<IntentCollector> mid(
        0.30, 25, mid_out,
        lob::ThresholdOrderGenerator<IntentCollector>::Pricing::Mid);
    mid.on_signal(sig(0.5));
    assert(mid_out.got.size() == 1 && mid_out.got[0].price == 1500500);
    // one-tick spread: the midpoint must not round onto the opposite touch
    mid.on_signal(lob::Signal{42, 1, -0.8, 100, 101, 50, 500});
    mid.on_signal(lob::Signal{42, 1, 0.8, 100, 101, 500, 50});
    assert(mid_out.got.size() == 3);
    assert(mid_out.got[1].action == Action::Sell && mid_out.got[1].price == 101);
    assert(mid_out.got[2].action == Action::Buy && mid_out.got[2].price == 100);
    mid.on_signal(lob::Signal{42, 1, 0.8, 100, 100, 500, 50});  // locked: no order
    assert(mid_out.got.size() == 3);
    std::puts("threshold .......... ok");
}

// ---- risk gate ---------------------------------------------------------------
static void test_risk_gate() {
    using Gate = lob::RiskGate<OrderCollector>;
    auto buy = [](uint32_t sh) {
        return lob::OrderIntent{42, 100, Action::Buy, 1500000, sh, 0.5};
    };
    auto sell = [](uint32_t sh) {
        return lob::OrderIntent{42, 100, Action::Sell, 1500000, sh, -0.5};
    };

    {
        // within limits: approved, monotonic refs from 1
        OrderCollector ok;
        lob::FillBook pos;
        Gate gate({100, 500}, pos, ok);
        gate.on_intent(buy(50));
        assert(ok.got.size() == 1 && gate.stat_intents == 1);
        assert(ok.got[0].ref == 1 && ok.got[0].shares == 50);
        assert(ok.got[0].locate == 42 && ok.got[0].limit_px == 1500000);
        for (int i = 0; i < 4; ++i) gate.on_intent(buy(1));
        assert(ok.got.size() == 5);
        for (size_t i = 0; i < ok.got.size(); ++i) assert(ok.got[i].ref == i + 1);
    }
    {
        // per-order size cap and zero-share reject
        OrderCollector ok;
        lob::FillBook pos;
        Gate gate({100, 500}, pos, ok);
        gate.on_intent(buy(101));
        assert(ok.got.empty() && gate.stat_rej_size == 1);
        gate.on_intent(buy(0));
        assert(ok.got.empty() && gate.stat_rej_zero == 1);
    }
    {
        // pessimistic projection against the per-symbol cap
        OrderCollector ok;
        lob::FillBook pos;
        Gate gate({1000, 100}, pos, ok);
        gate.on_intent(buy(80));  // approved (projected +80)
        pos.on_fill(lob::Fill{1, 42, 0, Action::Buy, 1500000, 80});
        assert(pos.net(42) == 80);
        gate.on_intent(buy(30));  // +110 projected: rejected
        assert(ok.got.size() == 1 && gate.stat_rej_pos == 1);
        gate.on_intent(buy(20));  // +100 projected: exactly at cap, fits
        assert(ok.got.size() == 2);
    }
    {
        // symmetric on the short side; reducing trades pass at the cap
        OrderCollector ok;
        lob::FillBook pos;
        Gate gate({1000, 50}, pos, ok);
        gate.on_intent(sell(50));
        pos.on_fill(lob::Fill{1, 42, 0, Action::Sell, 1500000, 50});
        assert(pos.net(42) == -50);
        gate.on_intent(sell(1));  // -51: rejected
        assert(gate.stat_rej_pos == 1);
        gate.on_intent(buy(50));  // back toward flat: approved
        assert(ok.got.size() == 2);
        assert(gate.approved() == 2);
    }
    std::puts("risk gate .......... ok");
}

// ---- matching engine ----------------------------------------------------------
static void test_matching_engine() {
    using Engine = lob::MatchingEngine<RecordingFills>;
    auto order = [](Action a, uint32_t sh, uint32_t limit) {
        return lob::SimOrder{7, 42, 100, a, limit, sh, 0.5};
    };

    lob::Market mkt;  // book: bid 200 @ 150.00, ask 100 @ 150.10
    mkt.add(1, 42, 0, 200, 1500000);
    mkt.add(2, 42, 1, 100, 1501000);

    {
        // crossable buy fills at the RESTING ask price, not our limit
        RecordingFills fills;
        Engine eng(mkt, fills);
        eng.on_order(order(Action::Buy, 50, 1501000));
        assert(fills.got.size() == 1);
        assert(fills.got[0].price == 1501000 && fills.got[0].shares == 50);
        assert(fills.got[0].ref == 7 && fills.got[0].action == Action::Buy);
        assert(fills.book.net(42) == 50);
        // zero market impact: the ITCH book is untouched by the fill
        auto t = mkt.top(42);
        assert(t.ask_qty == 100 && t.bid_qty == 200);
        assert(mkt.live_orders() == 2);
    }
    {
        // order bigger than the touch: partial fill, remainder dropped
        RecordingFills fills;
        Engine eng(mkt, fills);
        eng.on_order(order(Action::Buy, 150, 1501000));
        assert(fills.got.size() == 1 && fills.got[0].shares == 100);
        assert(eng.stat_partial == 1);
    }
    {
        // not crossable / wrong side / empty side
        RecordingFills fills;
        Engine eng(mkt, fills);
        eng.on_order(order(Action::Buy, 50, 1500500));  // below the ask
        assert(fills.got.empty());
        eng.on_order(order(Action::Sell, 75, 1500000));  // sell at the bid
        assert(fills.got.size() == 1);
        assert(fills.got[0].price == 1500000 && fills.got[0].shares == 75);
        lob::Market empty_book;
        Engine eng2(empty_book, fills);
        eng2.on_order(order(Action::Buy, 50, 9999999));  // no ask side at all
        assert(fills.got.size() == 1);
    }
    std::puts("matching engine .... ok");
}

// ---- full chain through the Feed hook -------------------------------------------
// ITCH bytes -> Feed -> book -> ImbalanceNode -> ThresholdOrderGenerator ->
// RiskGate -> MatchingEngine -> FillBook (which the gate reads back).
struct Chain {
    RecordingFills fills;
    lob::MatchingEngine<RecordingFills> engine;
    lob::RiskGate<lob::MatchingEngine<RecordingFills>> gate;
    lob::ThresholdOrderGenerator<lob::RiskGate<lob::MatchingEngine<RecordingFills>>> gen;
    lob::ImbalanceNode<decltype(gen)> node;

    Chain(const lob::Market& mkt, int64_t pos_cap)
        : engine(mkt, fills),
          gate({100, pos_cap}, fills.book, engine),
          gen(0.30, 25, gate),
          node(decltype(node)::kAll, gen) {}
};
using PipelineFeed = lob::Feed<lob::ImbalanceNode<
    lob::ThresholdOrderGenerator<lob::RiskGate<lob::MatchingEngine<RecordingFills>>>>>;

static void test_full_chain() {
    {
        PipelineFeed feed;
        Chain chain(feed.mkt, 200);
        feed.set_listener(chain.node);

        // ts=10: bid 100 / ask 100 -> imbalance 0, no intent
        push(feed, msg_A(1, 42, 'B', 100, 1500000, 10));
        push(feed, msg_A(10, 42, 'S', 100, 1500500, 10));
        assert(chain.gate.stat_intents == 0);

        // ts=20: +400 bid -> imb (500-100)/600 = +0.667 -> BUY 25 @ ask, fills
        push(feed, msg_A(2, 42, 'B', 400, 1500000, 20));
        assert(chain.fills.got.size() == 1);
        assert(chain.fills.got[0].action == Action::Buy);
        assert(chain.fills.got[0].price == 1500500);
        assert(chain.fills.got[0].shares == 25);
        assert(chain.fills.got[0].ts == 20);
        assert(chain.fills.book.net(42) == 25);

        // ts=30: +600 ask -> imb (500-700)/1200 = -0.167, deadband, nothing new
        push(feed, msg_A(11, 42, 'S', 600, 1500500, 30));
        assert(chain.fills.got.size() == 1);
        assert(chain.gate.stat_intents == 1);

        // the fill did NOT consume book liquidity (zero market impact)
        assert(feed.mkt.top(42).ask_qty == 700);
    }
    {
        // position cap stops the strategy: cap 40, first BUY 25 fills, next
        // BUY projects to 50 and is rejected while the book stays lopsided.
        PipelineFeed feed;
        Chain chain(feed.mkt, 40);
        feed.set_listener(chain.node);

        push(feed, msg_A(1, 42, 'B', 100, 1500000, 10));
        push(feed, msg_A(10, 42, 'S', 100, 1500500, 10));
        push(feed, msg_A(2, 42, 'B', 400, 1500000, 20));  // BUY fills
        push(feed, msg_A(3, 42, 'B', 100, 1500000, 30));  // BUY rejected
        assert(chain.fills.got.size() == 1);
        assert(chain.gate.stat_rej_pos == 1);
        assert(chain.fills.book.net(42) == 25);

        // deleting the big bid flips imbalance negative: SELL passes (reduces)
        push(feed, msg_D(2, 42, 40));
        push(feed, msg_D(3, 42, 41));
        // book now bid 100 / ask 100 -> imb 0 after deletes; add asks to tip it
        push(feed, msg_A(12, 42, 'S', 400, 1500500, 50));
        assert(chain.fills.got.size() == 2);
        assert(chain.fills.got[1].action == Action::Sell);
        assert(chain.fills.book.net(42) == 0);
    }
    std::puts("full chain ......... ok");
}

// ---- latency histogram ------------------------------------------------------
static void test_hist() {
    {
        lob::LatHist h;  // empty
        assert(h.count() == 0 && h.pct(0.5) == 0 && h.min() == 0 && h.max() == 0);
    }
    {
        lob::LatHist h;  // values < 64 are exact
        for (uint64_t v = 0; v < 64; ++v) h.record(v);
        assert(h.count() == 64 && h.min() == 0 && h.max() == 63);
        assert(h.pct(0.0) == 0);
        assert(h.pct(1.0) == 63);
        assert(h.pct(0.5) == 31);  // rank q*(n-1) convention, like RunResult
    }
    {
        // large values: bucket midpoint within 1/128 (~0.8%) of the truth
        lob::LatHist h;
        for (uint64_t v : {1000ull, 25000ull, 800000ull, 3000000000ull}) {
            lob::LatHist single;
            single.record(v);
            const uint64_t got = single.pct(0.5);
            const double err = double(got > v ? got - v : v - got) / double(v);
            assert(err <= 1.0 / 128.0 + 1e-9);
            h.record(v);
        }
        assert(h.count() == 4);
        assert(h.max() == 3000000000ull && h.min() == 1000);
        // p50 of {1000, 25000, 800000, 3e9}: rank 1 -> ~25000
        const uint64_t p50 = h.pct(0.5);
        assert(p50 > 24000 && p50 < 26000);
    }
    {
        lob::LatHist h;  // uniform 1..100000: p99 within a bucket of 99000
        for (uint64_t v = 1; v <= 100000; ++v) h.record(v);
        const uint64_t p99 = h.pct(0.99);
        assert(p99 > 97500 && p99 < 100500);
    }
    std::puts("lat hist ........... ok");
}

int main() {
    test_imbalance();
    test_threshold();
    test_risk_gate();
    test_matching_engine();
    test_full_chain();
    test_hist();
    std::puts("ALL PIPELINE TESTS PASSED");
    return 0;
}
