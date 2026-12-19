// Order path: strategy -> order manager -> OUCH bytes -> exchange, and back.
//
// Gateway wraps any strategy that runs in the simulator. The strategy calls
// send()/cancel() exactly as before; underneath, every order passes the risk
// checks, is written as a real OUCH message, and is read back by the exchange
// side from those bytes. Replies make the same trip the other way.
#pragma once

#include <cstring>
#include <string>

#include "oms.hpp"
#include "ouch.hpp"
#include "sim.hpp"

namespace lob {

template <class Strategy>
class Gateway {
  public:
    Gateway(Strategy s, const std::string& stock, OmsLimits limits)
        : strategy_(std::move(s)), oms_(limits) {
        std::memset(stock_, ' ', 8);
        std::memcpy(stock_, stock.data(), stock.size() < 8 ? stock.size() : 8);
    }

    template <class Sim>
    void on_book(Sim& sim, const Top& t, uint64_t ts) {
        top_ = t;
        oms_.check_loss(t.bid_px, t.ask_px);
        if (oms_.must_cancel_all()) oms_.cancel_all([&](uint64_t id) { wire_cancel(sim, id, ts); });
        Port<Sim> port{*this, sim};
        strategy_.on_book(port, t, ts);
    }
    template <class Sim>
    void on_fill(Sim& sim, const ExchangeReport& r, uint64_t ts) {
        receive({'E', r.ts, r.id, r.shares, r.price, r.maker ? 'A' : 'R'});
        Port<Sim> port{*this, sim};
        strategy_.on_fill(port, r, ts);
    }
    // Pull everything now and refuse new orders until the feed is whole again.
    template <class Sim>
    void on_feed_stale(Sim& sim, bool stale, uint64_t ts) {
        oms_.set_stale(stale);
        if (stale) oms_.cancel_all([&](uint64_t id) { wire_cancel(sim, id, ts); });
    }
    template <class Sim>
    void on_ack(Sim& sim, const ExchangeReport& r, uint64_t ts) {
        using K = ExchangeReport::Kind;
        if (r.kind == K::Accepted) receive({'A', r.ts, r.id, r.shares, r.price, 'L'});
        if (r.kind == K::Canceled) receive({'C', r.ts, r.id, r.shares, 0, 'U'});
        if (r.kind == K::Rejected) receive({'J', r.ts, r.id, 0, 0, 'H'});
        Port<Sim> port{*this, sim};
        if constexpr (requires { strategy_.on_ack(port, r, ts); }) strategy_.on_ack(port, r, ts);
    }

    OrderManager& oms() { return oms_; }
    const OrderManager& oms() const { return oms_; }
    Strategy& strategy() { return strategy_; }
    uint64_t bytes_out() const { return bytes_out_; }

  private:
    template <class Sim>
    struct Port {
        Gateway& g;
        Sim& sim;
        uint64_t send(uint8_t side, uint32_t price, uint32_t shares, bool ioc, uint64_t now) {
            uint64_t id = 0;
            if (g.oms_.submit(side, price, shares, g.top_.bid_px, g.top_.ask_px, now, id) != Refusal::None)
                return 0;
            ouch::Enter o{id, side, shares, price, ioc ? ouch::kIoc : ouch::kMarketHours, {}, 'Y'};
            std::memcpy(o.stock, g.stock_, 8);
            const auto bytes = ouch::encode(o);
            g.bytes_out_ += bytes.size();
            const auto got = ouch::decode_enter(bytes.data(), bytes.size());
            if (!got || sim.send(got->side, got->price, got->shares,
                                 got->time_in_force == ouch::kIoc, now) != id)
                g.oms_.trip(KillReason::UnknownReply);  // ids must stay in step
            return id;
        }
        void cancel(uint64_t id, uint64_t now) {
            if (g.oms_.request_cancel(id)) g.wire_cancel(sim, id, now);
        }
    };
    template <class Sim>
    void wire_cancel(Sim& sim, uint64_t id, uint64_t now) {
        const auto bytes = ouch::encode_cancel(id);
        bytes_out_ += bytes.size();
        if (const auto got = ouch::decode_cancel(bytes.data(), bytes.size())) sim.cancel(*got, now);
    }
    void receive(const ouch::Reply& from_exchange) {
        const auto bytes = ouch::encode(from_exchange);
        const auto r = ouch::decode_reply(bytes.data.data(), bytes.size);
        if (!r) { oms_.trip(KillReason::UnknownReply); return; }
        switch (r->type) {
            case 'A': oms_.on_accepted(r->id); break;
            case 'E': oms_.on_executed(r->id, r->shares, r->price); break;
            case 'C': oms_.on_canceled(r->id, r->shares); break;
            default:  oms_.on_rejected(r->id);
        }
    }

    Strategy strategy_;
    OrderManager oms_;
    Top top_;
    char stock_[8];
    uint64_t bytes_out_ = 0;
};

}  // namespace lob
