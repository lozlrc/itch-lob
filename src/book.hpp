// Limit order book, order-map-centric.
//
// The load-bearing observation about ITCH: Execute/Cancel/Delete/Replace carry
// ONLY an order reference -- no price, no side, no symbol. So the hot path is
// a lookup in the order table, and if each order remembers its price LEVEL,
// then executes/cancels/deletes never touch any sorted structure at all:
//
//   E/C/X/D/U : FlatMap lookup -> bump level qty in place          O(1)
//   A/F       : FlatMap lookup of (locate,side,price) -> level     O(1);
//               only a NEW level touches the sorted per-side vector
//   level dies: erase from sorted per-side vector (short memmove)
//
// The sorted structure is therefore a cold-path index used for ordering /
// best-price queries only — and after profiling a real day it is a sorted
// VECTOR, not a tree (see Book below). This is the standard shape of
// production feed handlers: hash-table-bound, not tree-bound.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "flat_hash.hpp"

namespace lob {

struct Order {          // 16 bytes
    uint32_t shares;
    uint32_t seq;       // arrival order: lower = earlier = ahead in the queue.
                        // Order refs can NOT stand in for this: on 07/30/2019
                        // 74% of new refs are lower than one already seen.
    uint32_t level;     // index into level pool
    uint16_t locate;
    uint8_t side;       // 0 = bid, 1 = ask
    uint8_t _pad;
};
static_assert(sizeof(Order) == 16);

struct Level {
    uint64_t qty;
    uint32_t price;
    uint32_t orders;
};

// Price levels per side as SORTED VECTORS with the BEST PRICE AT THE BACK
// (bids ascending, asks descending). Chosen over std::map after profiling a
// real trading day: level create/destroy (125M adds / 120M deletes) made
// tree-node malloc/free the top cost. Level lifecycle clusters near the top
// of book, so a vector insert/erase memmoves only the short tail behind the
// best -- and best-price queries become a back() load.
using Side = std::vector<std::pair<uint32_t, uint32_t>>;  // (price, level idx)

struct Book {
    Side bids;  // ascending price  -> best bid  = back()
    Side asks;  // descending price -> best ask  = back()
};

inline Side::iterator side_find(Side& v, uint32_t px, bool ascending) {
    return ascending
        ? std::lower_bound(v.begin(), v.end(), px,
                           [](const auto& a, uint32_t p) { return a.first < p; })
        : std::lower_bound(v.begin(), v.end(), px,
                           [](const auto& a, uint32_t p) { return a.first > p; });
}

struct Top {
    uint32_t bid_px = 0, ask_px = 0;
    uint64_t bid_qty = 0, ask_qty = 0;
};

class Market {
  public:
    // Table sizes are powers of two, chosen so a full NASDAQ day never grows
    // them mid-session (stat: growths()). 07/30/2019 peaks at 1.96M live
    // orders and crosses 734K live levels, which is where a 2^20 level table
    // used to stop the engine for ~9 ms. Pass larger values for busier days.
    explicit Market(size_t orders_pow2 = 22, size_t levels_pow2 = 21)
        : orders_(orders_pow2), lvlmap_(levels_pow2) {
        books_.resize(1 << 16);
        levels_.reserve(size_t(1) << levels_pow2);
        free_.reserve(size_t(1) << levels_pow2);
    }

    // ---- book mutations (the hot path) --------------------------------
    // Returns false, leaving the book untouched, if the order can't exist
    // (zero ref, size or price) or its ref is already live. Accepting a
    // duplicate ref would strand the first order's shares on a level that no
    // later message can ever clear.
    bool add(uint64_t ref, uint16_t locate, uint8_t side, uint32_t shares,
             uint32_t price) {
        if ((ref == 0) | (shares == 0) | (price == 0)) [[unlikely]] {
            ++stat_bad_order;
            return false;
        }
        Order* slot = orders_.insert_new(ref);
        if (!slot) [[unlikely]] { ++stat_dup_ref; return false; }
        uint64_t lk = lvlkey(locate, side, price);
        uint32_t li;
        if (uint32_t* p = lvlmap_.find(lk)) {
            li = *p;
        } else {
            li = alloc_level(price);
            lvlmap_.insert(lk, li);
            Book& b = books_[locate];
            Side& v = side == 0 ? b.bids : b.asks;
            v.insert(side_find(v, price, side == 0), {price, li});
        }
        Level& L = levels_[li];
        L.qty += shares;
        L.orders += 1;
        *slot = Order{shares, next_seq_++, li, locate, side, 0};
        ++stat_adds;
        if (orders_.size() > stat_peak_live) stat_peak_live = orders_.size();
        return true;
    }

    // Shared by Execute ('E'), Execute-with-price ('C') and Cancel ('X'):
    // shares leave the level the order is booked on. 'C' prints at a
    // different price, but the *book* impact is at the booked level.
    void reduce(uint64_t ref, uint32_t dec) {
        Order* o = orders_.find(ref);
        if (!o) { ++stat_unknown_ref; return; }
        if (dec > o->shares) { ++stat_over_reduce; dec = o->shares; }
        finish_reduce(ref, o, dec);
    }

    void remove(uint64_t ref) {  // 'D'
        Order* o = orders_.find(ref);
        if (!o) { ++stat_unknown_ref; return; }
        finish_reduce(ref, o, o->shares);
    }

    void replace(uint64_t orig, uint64_t nref, uint32_t shares, uint32_t price) {
        Order* o = orders_.find(orig);
        if (!o) { ++stat_unknown_ref; return; }
        uint16_t locate = o->locate;
        uint8_t side = o->side;
        finish_reduce(orig, o, o->shares);          // old order leaves in full
        if (!add(nref, locate, side, shares, price)) return;
        --stat_adds;                                // count as replace, not add
        ++stat_replaces;
    }

    // ---- queries (cold path) -------------------------------------------
    Top top(uint16_t locate) const {
        Top t;
        const Book& b = books_[locate];
        if (!b.bids.empty()) {
            const Level& L = levels_[b.bids.back().second];
            t.bid_px = L.price; t.bid_qty = L.qty;
        }
        if (!b.asks.empty()) {
            const Level& L = levels_[b.asks.back().second];
            t.ask_px = L.price; t.ask_qty = L.qty;
        }
        return t;
    }

    // Visit (price, qty) from the best level outward until `f` returns false.
    template <class F>
    void walk(uint16_t locate, uint8_t side, F&& f) const {
        const Book& b = books_[locate];
        const Side& v = side == 0 ? b.bids : b.asks;
        for (auto it = v.rbegin(); it != v.rend(); ++it)
            if (!f(levels_[it->second].price, levels_[it->second].qty)) return;
    }

    // Top-k (price, qty) pairs, best first.
    std::vector<std::pair<uint32_t, uint64_t>> depth(uint16_t locate, uint8_t side,
                                                     size_t k) const {
        std::vector<std::pair<uint32_t, uint64_t>> out;
        const Book& b = books_[locate];
        const Side& v = side == 0 ? b.bids : b.asks;
        for (auto it = v.rbegin(); it != v.rend() && out.size() < k; ++it)
            out.emplace_back(levels_[it->second].price, levels_[it->second].qty);
        return out;
    }

    const Order* order(uint64_t ref) const { return orders_.find(ref); }
    uint32_t price_of(const Order& o) const { return levels_[o.level].price; }
    // Arrival number the next accepted order will get.
    uint32_t next_seq() const { return next_seq_; }
    // Displayed shares at one exact price (0 if there is no such level).
    uint64_t qty_at(uint16_t locate, uint8_t side, uint32_t price) const {
        const uint32_t* li = lvlmap_.find(lvlkey(locate, side, price));
        return li ? levels_[*li].qty : 0;
    }

    void prefetch_order(uint64_t ref) const { orders_.prefetch(ref); }
    void prefetch_level(uint16_t locate, uint8_t side, uint32_t price) const {
        lvlmap_.prefetch(lvlkey(locate, side, price));
    }

    size_t live_orders() const { return orders_.size(); }
    size_t live_levels() const { return levels_.size() - free_.size(); }

    // Table growths since construction; anything but 0 was a latency stall.
    uint64_t growths() const { return orders_.growths() + lvlmap_.growths(); }
    // Every way the feed and the book can disagree, in one number.
    uint64_t anomalies() const {
        return stat_unknown_ref + stat_over_reduce + stat_zombie_level +
               stat_dup_ref + stat_bad_order;
    }

    // ---- stats ----------------------------------------------------------
    uint64_t stat_adds = 0, stat_replaces = 0;
    uint64_t stat_unknown_ref = 0, stat_over_reduce = 0, stat_zombie_level = 0;
    uint64_t stat_dup_ref = 0, stat_bad_order = 0;
    size_t stat_peak_live = 0;

  private:
    static inline uint64_t lvlkey(uint16_t locate, uint8_t side, uint32_t price) {
        return (uint64_t(locate) << 41) | (uint64_t(side) << 40) | uint64_t(price) << 1 | 1;
        // <<1|1 keeps the key nonzero even for price 0 / locate 0 (key 0 is
        // the FlatMap empty sentinel).
    }

    uint32_t alloc_level(uint32_t price) {
        uint32_t li;
        if (!free_.empty()) { li = free_.back(); free_.pop_back(); }
        else { li = uint32_t(levels_.size()); levels_.emplace_back(); }
        levels_[li] = Level{0, price, 0};
        return li;
    }

    void finish_reduce(uint64_t ref, Order* o, uint32_t dec) {
        Level& L = levels_[o->level];
        L.qty -= dec;
        o->shares -= dec;
        if (o->shares == 0) {
            L.orders -= 1;
            if (L.orders == 0) {
                if (L.qty != 0) { ++stat_zombie_level; L.qty = 0; }
                destroy_level(o->locate, o->side, L.price, o->level);
            }
            orders_.erase(ref);
        }
    }

    void destroy_level(uint16_t locate, uint8_t side, uint32_t price, uint32_t li) {
        Book& b = books_[locate];
        Side& v = side == 0 ? b.bids : b.asks;
        v.erase(side_find(v, price, side == 0));
        lvlmap_.erase(lvlkey(locate, side, price));
        free_.push_back(li);
    }

    std::vector<Book> books_;
    std::vector<Level> levels_;
    std::vector<uint32_t> free_;
    uint32_t next_seq_ = 1;
    FlatMap<Order> orders_;
    FlatMap<uint32_t> lvlmap_;
};

}  // namespace lob
