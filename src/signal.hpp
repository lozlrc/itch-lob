// Strategy layer: book events -> signal -> order intent.
//
// Nodes are chained by TEMPLATE PARAMETER, not by virtual interface: each node
// is templated on its downstream and calls it directly, so the whole
// hook -> imbalance -> threshold -> risk -> match chain is visible to the
// inliner and costs no indirect calls. The chain runs once per applied book
// event (the hot path of the pipeline binary), which is exactly where itch-lob
// refuses to pay for virtual dispatch. The trade-off is the usual one: node
// graphs are fixed at compile time. For a backtest engine that is the right
// trade; a config-driven runtime graph would move these calls to vtables.
//
// The strategy itself is deliberately the simplest thing that exercises the
// full tick-to-trade path. Top-of-book imbalance is a canonical "level 0"
// microstructure feature; a threshold rule on it is a smoke-test strategy,
// not alpha. The system around it is the point.
#pragma once

#include <cstdint>

#include "book.hpp"

namespace lob {

enum class Action : uint8_t { Buy = 0, Sell = 1 };

// Internal strategy signal. Carries best bid/ask (not just mid) so downstream
// can price aggressively (cross the spread) or passively without re-querying
// the book. Prices are raw ITCH ticks (1/10000 dollar), locates are the
// book's native symbol ids; the Feed's stock directory maps them to names.
struct Signal {
    uint16_t locate;
    uint64_t ts;         // ITCH timestamp, ns since midnight
    double imbalance;    // in [-1, +1]
    uint32_t bid_px;
    uint32_t ask_px;
    uint64_t bid_qty;
    uint64_t ask_qty;
};

// What the strategy wants to do. Not an order yet -- the risk gate decides
// whether it becomes one.
struct OrderIntent {
    uint16_t locate;
    uint64_t ts;
    Action action;
    uint32_t price;      // limit price, ITCH ticks
    uint32_t shares;
    double signal;       // forwarded for audit
};

// Top-of-book imbalance:  (bid_qty - ask_qty) / (bid_qty + ask_qty).
// +1 = all resting interest is bids (buy pressure), -1 = all asks. Emits one
// Signal per applied book event; skips events when either side is empty (no
// defined imbalance) and, if a target locate is set, events for other names.
//
// This is the Feed's book-event listener: it hangs off the hook in
// engine.hpp and reads the book through the const view the hook provides.
template <class Downstream>
class ImbalanceNode {
  public:
    static constexpr uint32_t kAll = ~0u;  // follow every symbol

    ImbalanceNode(uint32_t target_locate, Downstream& next)
        : target_(target_locate), next_(next) {}

    inline void on_book_event(const Market& mkt, uint16_t locate, uint64_t ts) {
        if (target_ != kAll && locate != target_) return;
        const Top t = mkt.top(locate);
        if (t.bid_px == 0 || t.ask_px == 0) return;  // one side empty
        const uint64_t total = t.bid_qty + t.ask_qty;
        if (total == 0) return;
        const double imb =
            double(int64_t(t.bid_qty) - int64_t(t.ask_qty)) / double(total);
        next_.on_signal(Signal{locate, ts, imb, t.bid_px, t.ask_px,
                               t.bid_qty, t.ask_qty});
    }

  private:
    uint32_t target_;
    Downstream& next_;
};

// Threshold rule: |imbalance| > threshold -> Buy/Sell `shares`.
//   Aggressive: price at the opposite touch (crosses the spread -> can match)
//   Mid:        price at midpoint, rounded AWAY from the opposite side so a
//               one-tick spread can't turn a passive order into a crossing
//               one; no order at all on a locked or crossed book
// Below threshold -> no intent. Emits on every qualifying event; it has no
// memory, so a persistently lopsided book fires it repeatedly and the risk
// gate's position cap is what stops the bleeding. That is intentional: it
// stress-tests the gate at real-day message rates.
template <class Downstream>
class ThresholdOrderGenerator {
  public:
    enum class Pricing : uint8_t { Aggressive, Mid };

    ThresholdOrderGenerator(double threshold, uint32_t shares, Downstream& next,
                            Pricing mode = Pricing::Aggressive)
        : threshold_(threshold), shares_(shares), next_(next), mode_(mode) {}

    inline void on_signal(const Signal& s) {
        Action action;
        if (s.imbalance > threshold_) action = Action::Buy;
        else if (s.imbalance < -threshold_) action = Action::Sell;
        else return;  // inside the deadband
        uint32_t px;
        if (mode_ == Pricing::Aggressive) {
            px = action == Action::Buy ? s.ask_px : s.bid_px;
        } else {
            if (s.bid_px >= s.ask_px) return;
            const uint64_t sum = uint64_t(s.bid_px) + uint64_t(s.ask_px);
            px = uint32_t(action == Action::Buy ? sum / 2 : (sum + 1) / 2);
        }
        next_.on_intent(OrderIntent{s.locate, s.ts, action, px, shares_,
                                    s.imbalance});
    }

  private:
    double threshold_;
    uint32_t shares_;
    Downstream& next_;
    Pricing mode_;
};

}  // namespace lob
