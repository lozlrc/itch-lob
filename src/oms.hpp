// Order manager: what we have told the exchange, what it has told us, and
// whether we are allowed to say anything else.
//
// The position check assumes the worst that can still happen: every live order
// on that side fills, including ones we have asked to cancel but whose cancel
// hasn't been confirmed. Checking filled position alone (exec.hpp's RiskGate)
// lets a burst of orders sail past the limit while the fills are in flight.
//
// The kill switch latches. Once tripped, by hand or by one of the automatic
// triggers, nothing new goes out and everything live gets cancelled until a
// person calls reset().
#pragma once

#include <cstdint>
#include <vector>

namespace lob {

enum class Refusal : uint8_t { None, Killed, StaleFeed, OrderSize, Position, OpenOrders, Collar, Rate };
enum class KillReason : uint8_t { None, Manual, Loss, Rejects, UnknownReply };

struct OmsLimits {
    uint32_t max_order_shares = 1000;
    int64_t max_position = 1000;       // worst case, per symbol
    uint32_t max_open_orders = 20;
    uint32_t collar_bps = 500;         // how far through the far side a price may be
    uint32_t max_orders_per_second = 10'000;
    int64_t max_loss = 0;              // ticks x shares; 0 = off
    uint32_t max_rejects = 10;
};

class OrderManager {
  public:
    enum class State : uint8_t { PendingNew, Live, PendingCancel, Dead };
    struct Order {
        uint32_t shares, leaves, price;
        uint8_t side;
        State state;
    };

    explicit OrderManager(OmsLimits l = {}) : lim_(l) {}

    // Pre-trade checks. On Refusal::None the order is recorded and `id` is set.
    Refusal submit(uint8_t side, uint32_t price, uint32_t shares, uint32_t bid, uint32_t ask,
                   uint64_t now, uint64_t& id) {
        const Refusal r = check(side, price, shares, bid, ask, now);
        if (r != Refusal::None) { ++refused_[size_t(r)]; return r; }
        orders_.push_back({shares, shares, price, side, State::PendingNew});
        id = orders_.size();  // ids are 1, 2, 3, ...
        open_[side] += shares;
        ++open_orders_;
        ++sent_this_second_;
        return r;
    }
    // True if a cancel should go out (the order is live and not already asked).
    bool request_cancel(uint64_t id) {
        Order* o = find(id);
        if (!o || o->state == State::Dead || o->state == State::PendingCancel) return false;
        o->state = State::PendingCancel;
        return true;
    }

    // ---- exchange replies -------------------------------------------------
    void on_accepted(uint64_t id) {
        if (Order* o = known(id); o && o->state == State::PendingNew) o->state = State::Live;
    }
    void on_executed(uint64_t id, uint32_t shares, uint32_t price) {
        Order* o = known(id);
        if (!o) return;
        if (shares > o->leaves) { trip(KillReason::UnknownReply); shares = o->leaves; }
        const int64_t s = o->side == 0 ? int64_t(shares) : -int64_t(shares);
        position_ += s;
        cash_ -= s * int64_t(price);
        shrink(*o, shares);
    }
    void on_canceled(uint64_t id, uint32_t shares) {
        if (Order* o = known(id)) shrink(*o, shares < o->leaves ? shares : o->leaves);
    }
    void on_rejected(uint64_t id) {
        Order* o = known(id);
        if (!o) return;
        shrink(*o, o->leaves);
        if (++rejects_ >= lim_.max_rejects) trip(KillReason::Rejects);
    }

    // ---- kill switch --------------------------------------------------------
    void trip(KillReason why) { if (killed_ == KillReason::None) killed_ = why; }
    void reset() { killed_ = KillReason::None; rejects_ = 0; }
    void set_stale(bool stale) { stale_ = stale; }  // feed has a known gap
    void check_loss(uint32_t bid, uint32_t ask) {
        if (lim_.max_loss > 0 && bid && ask && pnl(bid, ask) <= -lim_.max_loss) trip(KillReason::Loss);
    }
    bool must_cancel_all() const { return killed_ != KillReason::None || stale_; }
    // Visits every order that still needs a cancel sent, and marks it.
    template <class F>
    void cancel_all(F&& send) {
        if (open_orders_ == 0) return;
        for (uint64_t id = first_open(); id <= orders_.size(); ++id)
            if (request_cancel(id)) send(id);
    }

    int64_t position() const { return position_; }
    uint64_t open_shares(uint8_t side) const { return open_[side]; }
    uint32_t open_orders() const { return open_orders_; }
    int64_t pnl(uint32_t bid, uint32_t ask) const {
        return cash_ + position_ * (int64_t(bid) + int64_t(ask)) / 2;
    }
    KillReason killed() const { return killed_; }
    uint64_t refused(Refusal r) const { return refused_[size_t(r)]; }
    uint64_t unknown_replies() const { return unknown_; }
    uint64_t sent() const { return orders_.size(); }
    const Order* get(uint64_t id) const { return id && id <= orders_.size() ? &orders_[id - 1] : nullptr; }

  private:
    Refusal check(uint8_t side, uint32_t price, uint32_t shares, uint32_t bid, uint32_t ask,
                  uint64_t now) {
        if (killed_ != KillReason::None) return Refusal::Killed;
        if (stale_) return Refusal::StaleFeed;
        if (shares == 0 || shares > lim_.max_order_shares) return Refusal::OrderSize;
        const int64_t worst = side == 0 ? position_ + int64_t(open_[0]) + int64_t(shares)
                                        : -position_ + int64_t(open_[1]) + int64_t(shares);
        if (worst > lim_.max_position) return Refusal::Position;
        if (open_orders_ >= lim_.max_open_orders) return Refusal::OpenOrders;
        const uint64_t far = side == 0 ? ask : bid, p = price;
        const uint64_t slack = far * lim_.collar_bps / 10'000;
        if (far == 0 || price == 0 || (side == 0 ? p > far + slack : p + slack < far)) return Refusal::Collar;
        const uint64_t second = now / 1'000'000'000;
        if (second != this_second_) { this_second_ = second; sent_this_second_ = 0; }
        if (sent_this_second_ >= lim_.max_orders_per_second) return Refusal::Rate;
        return Refusal::None;
    }
    Order* find(uint64_t id) { return id && id <= orders_.size() ? &orders_[id - 1] : nullptr; }
    // A reply about an order we never sent, or one that is finished, means our
    // picture of the world is wrong. Stop rather than trade on it.
    Order* known(uint64_t id) {
        Order* o = find(id);
        if (o && o->state != State::Dead) return o;
        ++unknown_;
        trip(KillReason::UnknownReply);
        return nullptr;
    }
    void shrink(Order& o, uint32_t by) {
        o.leaves -= by;
        open_[o.side] -= by;
        if (o.leaves == 0) { o.state = State::Dead; --open_orders_; }
    }
    uint64_t first_open() {
        while (low_ < orders_.size() && orders_[low_].state == State::Dead) ++low_;
        return low_ + 1;
    }

    OmsLimits lim_;
    std::vector<Order> orders_;
    uint64_t low_ = 0;  // everything below this index is dead
    uint64_t open_[2] = {0, 0};
    uint32_t open_orders_ = 0, rejects_ = 0;
    int64_t position_ = 0, cash_ = 0;
    KillReason killed_ = KillReason::None;
    bool stale_ = false;
    uint64_t this_second_ = 0, sent_this_second_ = 0, unknown_ = 0;
    uint64_t refused_[8] = {};
};

}  // namespace lob
