// A deliberately plain market maker: join the best bid and the best ask with a
// fixed size, stand aside on the side the book is leaning against, respect a
// position limit, go flat before the close. It is here to give the simulator
// something to price, not because it makes money.
#pragma once

#include <cstdint>

#include "sim.hpp"

namespace lob {

class QuoteMaker {
  public:
    struct Config {
        uint32_t size = 100;
        int64_t max_position = 300;
        double lean = 0.5;  // |imbalance| beyond which the weak side is pulled
        uint64_t start = hms(9, 35), stop = hms(15, 50), flat = hms(15, 51);
    };
    static constexpr uint64_t hms(uint64_t h, uint64_t m) {
        return (h * 3600 + m * 60) * 1'000'000'000ull;
    }

    QuoteMaker() = default;
    explicit QuoteMaker(Config c) : cfg_(c) {}

    template <class Sim>
    void on_book(Sim& sim, const Top& t, uint64_t ts) {
        if (ts < cfg_.start || !t.bid_px || !t.ask_px || t.bid_px >= t.ask_px) return;
        if (ts >= cfg_.stop) return wind_down(sim, t, ts);
        const double b = double(t.bid_qty), a = double(t.ask_qty);
        const double imb = (b - a) / (b + a);
        const int64_t size = cfg_.size;
        quote(sim, 0, pos_ + size <= cfg_.max_position && imb > -cfg_.lean ? t.bid_px : 0, ts);
        quote(sim, 1, pos_ - size >= -cfg_.max_position && imb < cfg_.lean ? t.ask_px : 0, ts);
    }

    template <class Sim>
    void on_fill(Sim&, const ExchangeReport& r, uint64_t) {
        pos_ += r.side == 0 ? int64_t(r.shares) : -int64_t(r.shares);
        for (Quote& q : quote_)
            if (q.id == r.id && r.left == 0) q = {};
    }

    // An order that was rejected, or cancelled by someone other than us, is not
    // a live quote. Forget it, or we'd sit there believing we are in the market.
    template <class Sim>
    void on_ack(Sim&, const ExchangeReport& r, uint64_t) {
        if (r.kind == ExchangeReport::Kind::Accepted) return;
        for (Quote& q : quote_)
            if (q.id == r.id) q = {};
    }

    int64_t position() const { return pos_; }  // as far as WE know

  private:
    struct Quote { uint64_t id = 0; uint32_t price = 0; };

    template <class Sim>
    void quote(Sim& sim, uint8_t side, uint32_t want, uint64_t ts) {
        Quote& q = quote_[side];
        if (q.price == want) return;
        if (q.id) sim.cancel(q.id, ts);
        q = {};
        if (want)
            if (const uint64_t id = sim.send(side, want, cfg_.size, false, ts)) q = {id, want};
    }
    template <class Sim>
    void wind_down(Sim& sim, const Top& t, uint64_t ts) {
        quote(sim, 0, 0, ts);
        quote(sim, 1, 0, ts);
        if (ts < cfg_.flat || pos_ == 0 || ts < retry_) return;
        // Never more than the normal order size: one order for the whole position
        // can be bigger than the risk limit allows, and then we'd never get out.
        const bool sell = pos_ > 0;
        const int64_t left = sell ? pos_ : -pos_;
        const uint32_t size = left < int64_t(cfg_.size) ? uint32_t(left) : cfg_.size;
        sim.send(sell, sell ? t.bid_px : t.ask_px, size, true, ts);
        retry_ = ts + 1'000'000'000;  // the rest, or another try, in a second
    }

    Config cfg_;
    Quote quote_[2];
    int64_t pos_ = 0;
    uint64_t retry_ = 0;
};

}  // namespace lob
