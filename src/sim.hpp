// Exchange simulator with the three things a backtest usually leaves out:
// a place in the queue, time on the wire, and fees.
//
// Queue position. ITCH shows every resting order, so when ours arrives at a
// price we know exactly which shares are ahead of it, and every later
// execution or cancel names the order it hit. Each book order carries its
// arrival number (Order::seq), so for an order of ours that joined at
// `join_seq`:
//
//   order with seq <  join_seq trades or cancels -> we move up
//   order with seq >= join_seq trades            -> the trade got past us; it
//                                                   would have hit us first
//   a trade at a worse price, or a new opposite
//   order priced through us                      -> we would have been filled
//
// FillModel::Touch is the usual shortcut, kept to measure what it costs: any
// trade at our price fills us, as if we were always first in line.
//
// Latency. Orders and cancels reach the exchange `latency_ns` after the
// decision, and we hear about fills `ack_ns` after they happen. A cancel that
// is still in flight does not stop a fill.
//
// Still assumed away: our orders don't change what anyone else did. That is
// fair for a few hundred shares in a liquid name and wrong for real size.
// Trades against hidden orders ('P') are ignored, which understates fills.
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

#include "engine.hpp"

namespace lob {

enum class FillModel : uint8_t { Touch, Queue };

struct SimConfig {
    FillModel fills = FillModel::Queue;
    uint64_t latency_ns = 0;   // our decision -> exchange
    uint64_t ack_ns = 0;       // exchange event -> we know
    int64_t taker_fee = 0;     // ticks (1/10000 dollar) per share, paid
    int64_t maker_rebate = 0;  // ticks per share, received
    uint64_t markout_ns = 1'000'000'000;
};

struct ExchangeReport {
    enum class Kind : uint8_t { Filled, Accepted, Canceled, Rejected };
    uint64_t ts, id;
    uint32_t price, shares;
    uint32_t left;      // shares still working
    uint8_t side;       // 0 = we bought, 1 = we sold
    bool maker;
    Kind kind = Kind::Filled;
};

// Cash and position in exact integer ticks.
struct Account {
    int64_t position = 0, cash = 0, fees = 0;
    uint64_t maker_fills = 0, taker_fills = 0, shares = 0;
    int64_t marked(uint32_t bid, uint32_t ask) const {  // position valued at mid
        return cash - fees + position * (int64_t(bid) + int64_t(ask)) / 2;
    }
};

// One strategy trading one symbol under one set of assumptions. Strategy needs:
//   on_book(Sim&, const Top&, ts)   after each change to its symbol's book
//   on_fill(Sim&, const ExchangeReport&, ts)
//   on_ack(Sim&, const ExchangeReport&, ts)   optional: accepts, cancels, rejects
template <class Strategy>
class SymbolSim {
  public:
    SymbolSim(uint16_t locate, SimConfig cfg, Strategy strategy)
        : cfg_(cfg), strategy_(std::move(strategy)), locate_(locate) {}

    // ---- what the strategy can do -----------------------------------------
    uint64_t send(uint8_t side, uint32_t price, uint32_t shares, bool ioc, uint64_t now) {
        to_exchange_.push_back({now + cfg_.latency_ns, ++last_id_, price, shares, side, ioc, false});
        return last_id_;
    }
    void cancel(uint64_t id, uint64_t now) {
        to_exchange_.push_back({now + cfg_.latency_ns, id, 0, 0, 0, false, true});
    }

    // ---- driven by the feed -----------------------------------------------
    void on_clock(const Market& mkt, uint64_t ts) {
        // Deliver everything that lands before this message, in time order.
        while (true) {
            const uint64_t a = to_exchange_.empty() ? kNever : to_exchange_.front().at;
            const uint64_t b = to_us_.empty() ? kNever : to_us_.front().ts + cfg_.ack_ns;
            if (std::min(a, b) > ts) break;
            if (b <= a) {
                const ExchangeReport r = to_us_.front();
                to_us_.pop_front();
                if (r.kind == ExchangeReport::Kind::Filled)
                    strategy_.on_fill(*this, r, b);
                else if constexpr (requires { strategy_.on_ack(*this, r, b); })
                    strategy_.on_ack(*this, r, b);
            } else {
                const Wire w = to_exchange_.front();
                to_exchange_.pop_front();
                w.cancel ? exchange_cancel(w.id, w.at) : exchange_new(mkt, w);
            }
        }
        while (!markouts_.empty() && markouts_.front().due <= ts) {
            const Markout& k = markouts_.front();
            const Top t = mkt.top(locate_);
            if (t.bid_px && t.ask_px) {
                const int64_t mid2 = int64_t(t.bid_px) + int64_t(t.ask_px);
                const int64_t move2 = mid2 - 2 * int64_t(k.price);
                markout2_ += (k.side == 0 ? move2 : -move2) * k.shares;
                markout_shares_ += k.shares;
            }
            markouts_.pop_front();
        }
    }

    void on_resting(const Resting& e) {
        if (cfg_.fills == FillModel::Queue)
            for (Working& w : working_)
                if (w.side == e.side && w.price == e.price && e.seq < w.join_seq)
                    w.ahead -= std::min<uint64_t>(w.ahead, e.shares);
        if (!e.executed) return;
        share_out(e.side, e.shares, e.ts, [&](const Working& w) {
            if (w.price == e.price) return cfg_.fills == FillModel::Touch || e.seq >= w.join_seq;
            return worse(e.side, e.price, w.price);
        });
    }

    void on_added(const Added& e) {
        share_out(e.side ^ 1, e.shares, e.ts, [&](const Working& w) {
            return w.side == 0 ? e.price <= w.price : e.price >= w.price;
        });
    }

    void on_book(const Market& mkt, uint64_t ts) {
        if (trading_) strategy_.on_book(*this, mkt.top(locate_), ts);
    }
    void on_trading_state(bool trading) { trading_ = trading; }
    // The feed has lost messages or gone quiet: our book may be wrong. Goes
    // straight to the strategy rather than waiting for a book update, because
    // the missing thing IS the book updates.
    void on_feed_stale(bool stale, uint64_t ts) {
        if constexpr (requires { strategy_.on_feed_stale(*this, stale, ts); })
            strategy_.on_feed_stale(*this, stale, ts);
    }

    // ---- results ------------------------------------------------------------
    const Account& account() const { return acct_; }
    Strategy& strategy() { return strategy_; }
    const Strategy& strategy() const { return strategy_; }
    int64_t peak_position() const { return peak_; }  // largest |position| reached
    uint16_t locate() const { return locate_; }
    uint64_t ahead_of(uint64_t id) const {
        for (const Working& w : working_) if (w.id == id) return w.ahead;
        return 0;
    }
    size_t working() const { return working_.size(); }
    uint64_t rejected() const { return rejected_; }
    uint64_t late_cancels() const { return late_cancels_; }
    // Average ticks the mid moved in our favour `markout_ns` after each fill.
    // Negative = we were mostly filled just before the price went against us.
    uint64_t markout_shares() const { return uint64_t(markout_shares_); }
    double avg_markout() const {
        return markout_shares_ ? double(markout2_) / 2.0 / double(markout_shares_) : 0.0;
    }

  private:
    static constexpr uint64_t kNever = ~0ull;
    struct Wire { uint64_t at, id; uint32_t price, shares; uint8_t side; bool ioc, cancel; };
    struct Working {
        uint64_t id, ahead;
        uint32_t price, left, join_seq;
        uint8_t side;
    };
    struct Markout { uint64_t due; uint32_t price, shares; uint8_t side; };

    static bool worse(uint8_t side, uint32_t a, uint32_t b) { return side == 0 ? a < b : a > b; }

    void exchange_new(const Market& mkt, const Wire& w) {
        using K = ExchangeReport::Kind;
        if (!trading_) {
            ++rejected_;
            to_us_.push_back({w.at, w.id, w.price, 0, 0, w.side, false, K::Rejected});
            return;
        }
        to_us_.push_back({w.at, w.id, w.price, w.shares, w.shares, w.side, false, K::Accepted});
        uint32_t left = w.shares;
        // Take displayed liquidity level by level, up to the limit price.
        const uint8_t opp = w.side ^ 1;
        mkt.walk(locate_, opp, [&](uint32_t px, uint64_t qty) {
            if (left == 0 || worse(opp, px, w.price)) return false;
            const uint32_t got = uint32_t(std::min<uint64_t>(left, qty));
            left -= got;
            book_fill(w.id, w.side, px, got, left, false, w.at);
            return true;
        });
        if (left && w.ioc)
            to_us_.push_back({w.at, w.id, w.price, left, 0, w.side, false, K::Canceled});
        if (left == 0 || w.ioc) return;
        working_.push_back({w.id, mkt.qty_at(locate_, w.side, w.price), w.price, left,
                            mkt.next_seq(), w.side});
    }
    void exchange_cancel(uint64_t id, uint64_t ts) {
        for (size_t i = 0; i < working_.size(); ++i)
            if (working_[i].id == id) {
                const Working& w = working_[i];
                to_us_.push_back({ts, id, w.price, w.left, 0, w.side, false,
                                  ExchangeReport::Kind::Canceled});
                working_.erase(working_.begin() + long(i));
                return;
            }
        ++late_cancels_;  // already gone; a real exchange stays silent too
    }
    // One event can only trade so many shares. Hand them to our eligible orders
    // in exchange priority: best price first, then the one that arrived first.
    template <class Eligible>
    void share_out(uint8_t side, uint32_t shares, uint64_t ts, Eligible eligible) {
        while (shares) {
            size_t best = working_.size();
            for (size_t i = 0; i < working_.size(); ++i)
                if (working_[i].side == side && eligible(working_[i]) &&
                    (best == working_.size() || worse(side, working_[best].price, working_[i].price)))
                    best = i;
            if (best == working_.size()) return;
            Working& w = working_[best];
            const uint32_t got = std::min(w.left, shares);
            shares -= got;
            w.left -= got;
            book_fill(w.id, side, w.price, got, w.left, true, ts);
            if (w.left == 0) working_.erase(working_.begin() + long(best));
        }
    }
    void book_fill(uint64_t id, uint8_t side, uint32_t px, uint32_t sh, uint32_t left,
                   bool maker, uint64_t ts) {
        const int64_t s = int64_t(sh);
        acct_.position += side == 0 ? s : -s;
        peak_ = std::max(peak_, acct_.position < 0 ? -acct_.position : acct_.position);
        acct_.cash += (side == 0 ? -s : s) * int64_t(px);
        acct_.fees += maker ? -cfg_.maker_rebate * s : cfg_.taker_fee * s;
        acct_.shares += sh;
        ++(maker ? acct_.maker_fills : acct_.taker_fills);
        to_us_.push_back({ts, id, px, sh, left, side, maker});
        if (maker) markouts_.push_back({ts + cfg_.markout_ns, px, sh, side});
    }

    SimConfig cfg_;
    Strategy strategy_;
    uint16_t locate_;
    bool trading_ = true;
    uint64_t last_id_ = 0, rejected_ = 0, late_cancels_ = 0;
    std::deque<Wire> to_exchange_;
    std::deque<ExchangeReport> to_us_;
    std::vector<Working> working_;
    std::deque<Markout> markouts_;
    Account acct_;
    int64_t markout2_ = 0, markout_shares_ = 0, peak_ = 0;
};

// Runs many independent sims off one pass over the feed. They can share it
// because none of them touches the book.
template <class Strategy>
class SimFarm {
  public:
    SimFarm() : by_locate_(1 << 16) {}
    SymbolSim<Strategy>& add(uint16_t locate, SimConfig cfg, Strategy s) {
        sims_.push_back(std::make_unique<SymbolSim<Strategy>>(locate, cfg, std::move(s)));
        by_locate_[locate].push_back(sims_.back().get());
        return *sims_.back();
    }
    // The clock only has to advance a symbol's sims when that symbol's book is
    // about to be read or changed: nothing can differ in between.
    void on_resting(const Market& mkt, const Resting& e) {
        for (auto* s : by_locate_[e.locate]) { s->on_clock(mkt, e.ts); s->on_resting(e); }
    }
    void on_added(const Market&, const Added& e) {
        for (auto* s : by_locate_[e.locate]) s->on_added(e);
    }
    void on_before_add(const Market& mkt, uint16_t locate, uint64_t ts) {
        for (auto* s : by_locate_[locate]) s->on_clock(mkt, ts);
    }
    void on_book_event(const Market& mkt, uint16_t locate, uint64_t ts) {
        for (auto* s : by_locate_[locate]) s->on_book(mkt, ts);
    }
    void on_trading_state(uint16_t locate, bool trading) {
        for (auto* s : by_locate_[locate]) s->on_trading_state(trading);
    }
    void on_feed_stale(bool stale, uint64_t ts) {
        for (auto& s : sims_) s->on_feed_stale(stale, ts);
    }
    // After the last message: let everything still in flight land.
    void finish(const Market& mkt) {
        for (auto& s : sims_) s->on_clock(mkt, ~0ull - 1);
    }
    const std::vector<std::unique_ptr<SymbolSim<Strategy>>>& sims() const { return sims_; }

  private:
    std::vector<std::vector<SymbolSim<Strategy>*>> by_locate_;
    std::vector<std::unique_ptr<SymbolSim<Strategy>>> sims_;
};

}  // namespace lob
