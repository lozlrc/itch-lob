// Execution layer: order intent -> risk gate -> simulated match -> fill.
//
// Same static-dispatch convention as signal.hpp: RiskGate and MatchingEngine
// are templated on their downstream, everything inlines, no vtables on the
// per-event path.
//
// THE HONEST ASSUMPTION, stated up front: the matching engine has ZERO MARKET
// IMPACT. It never mutates the ITCH-driven book -- it takes the Market by
// const reference, so the compiler enforces it. The recorded feed already
// contains what every other participant did WITHOUT us; if the backtest also
// consumed resting liquidity, those shares would be double-counted (once by
// us, once by whoever actually traded them in the recording). Zero impact
// tracks reality well when our size is small relative to the touch, and
// degrades as the strategy scales -- at which point you need an impact model,
// not a bigger backtest. Matching is also single-level: a marketable order
// fills at the touch for min(order, touch) and the remainder is DROPPED, not
// rested and not walked deeper. Both simplifications are the standard
// credible-backtest starting point; both are the first two things to upgrade.
#pragma once

#include <cstdint>
#include <vector>

#include "book.hpp"
#include "signal.hpp"

namespace lob {

// An approved intent, stamped with a monotonic ref by the risk gate.
struct SimOrder {
    uint64_t ref;
    uint16_t locate;
    uint64_t ts;
    Action action;
    uint32_t limit_px;   // never fills worse than this
    uint32_t shares;
    double signal;       // forwarded for audit
};

// One matched trade. Single-level matching means at most one Fill per Order.
struct Fill {
    uint64_t ref;
    uint16_t locate;
    uint64_t ts;
    Action action;       // direction of OUR order, not the resting side
    uint32_t price;
    uint32_t shares;
};

// Terminal fill sink: signed net position per locate (Buy adds, Sell
// subtracts) plus running totals. The risk gate reads positions from here --
// fills flow engine -> FillBook, the gate holds a const reference, and that
// one-way flow is what breaks the gate<->engine reference cycle that a
// listener-interface design papers over with pointers.
class FillBook {
  public:
    FillBook() : net_(1 << 16, 0) {}

    inline void on_fill(const Fill& f) {
        net_[f.locate] +=
            f.action == Action::Buy ? int64_t(f.shares) : -int64_t(f.shares);
        ++stat_fills;
        stat_shares += f.shares;
        stat_notional += uint64_t(f.shares) * f.price;
    }

    int64_t net(uint16_t locate) const { return net_[locate]; }

    // Number of locates with a nonzero position (cold-path report helper).
    size_t open_positions() const {
        size_t n = 0;
        for (int64_t p : net_)
            if (p != 0) ++n;
        return n;
    }

    uint64_t stat_fills = 0;
    uint64_t stat_shares = 0;
    uint64_t stat_notional = 0;  // ITCH ticks (1/10000 dollar) x shares

  private:
    std::vector<int64_t> net_;
};

// Pre-trade risk gate. Hard gate: nothing reaches the engine without passing.
//   - max_shares_per_order: cap on a single order
//   - max_position_per_symbol: cap on |projected net position| per locate,
//     PESSIMISTIC projection -- assume the order fills in full. Positions come
//     from actual fills (via the FillBook the gate reads), so intents that
//     never fill don't consume position budget.
// Rejections are counted per reason; at 282M messages/day a log line per
// reject would be its own performance bug.
template <class Downstream>
class RiskGate {
  public:
    struct Limits {
        uint32_t max_shares_per_order;
        int64_t max_position_per_symbol;  // absolute value
    };

    RiskGate(Limits limits, const FillBook& positions, Downstream& next)
        : limits_(limits), positions_(positions), next_(next) {}

    inline void on_intent(const OrderIntent& i) {
        ++stat_intents;
        if (i.shares == 0) {
            ++stat_rej_zero;
            return;
        }
        if (i.shares > limits_.max_shares_per_order) {
            ++stat_rej_size;
            return;
        }
        const int64_t cur = positions_.net(i.locate);
        const int64_t delta =
            i.action == Action::Buy ? int64_t(i.shares) : -int64_t(i.shares);
        const int64_t projected = cur + delta;
        const int64_t mag = projected < 0 ? -projected : projected;
        if (mag > limits_.max_position_per_symbol) {
            ++stat_rej_pos;
            return;
        }
        next_.on_order(SimOrder{next_ref_++, i.locate, i.ts, i.action, i.price,
                             i.shares, i.signal});
    }

    uint64_t stat_intents = 0;
    uint64_t stat_rej_zero = 0;  // zero shares
    uint64_t stat_rej_size = 0;  // max_shares_per_order
    uint64_t stat_rej_pos = 0;   // max_position_per_symbol (projected)
    uint64_t approved() const {
        return stat_intents - stat_rej_zero - stat_rej_size - stat_rej_pos;
    }

  private:
    Limits limits_;
    const FillBook& positions_;
    Downstream& next_;
    uint64_t next_ref_ = 1;  // 0 stays free as a sentinel
};

// Simulated matching engine, zero market impact (see file header).
//   Buy:  fills at best ask iff limit_px >= best ask, min(shares, ask qty)
//   Sell: symmetric against best bid
// Top's px == 0 means that side of the book is empty (real ITCH prices are
// never 0), so the empty-side check and the crossability check stay branchy
// but trivial.
template <class FillSink>
class MatchingEngine {
  public:
    MatchingEngine(const Market& mkt, FillSink& fills)
        : mkt_(mkt), fills_(fills) {}

    inline void on_order(const SimOrder& o) {
        ++stat_orders;
        const Top t = mkt_.top(o.locate);
        uint32_t px;
        uint64_t avail;
        if (o.action == Action::Buy) {
            if (t.ask_px == 0 || t.ask_px > o.limit_px) return;  // not crossable
            px = t.ask_px;
            avail = t.ask_qty;
        } else {
            if (t.bid_px == 0 || t.bid_px < o.limit_px) return;
            px = t.bid_px;
            avail = t.bid_qty;
        }
        if (avail == 0) return;
        const uint32_t matched =
            o.shares < avail ? o.shares : uint32_t(avail);
        if (matched < o.shares) ++stat_partial;  // remainder dropped (v1)
        fills_.on_fill(Fill{o.ref, o.locate, o.ts, o.action, px, matched});
    }

    uint64_t stat_orders = 0;
    uint64_t stat_partial = 0;

  private:
    const Market& mkt_;
    FillSink& fills_;
};

}  // namespace lob
