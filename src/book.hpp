// Orders point to stable indices in a shared pool. A sorted vector for each
// symbol and side is the only price index. Updates to existing orders skip
// the search unless the last order at that price leaves.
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

// Most changes are close to the best price. Check a short suffix first,
// then binary-search the rest so deep prices still cost O(log n) to find.
inline Side::const_iterator side_find(const Side& v, uint32_t px, bool ascending) {
    auto before = [ascending](const auto& level, uint32_t p) {
        return ascending ? level.first < p : level.first > p;
    };
    auto end = v.end();
    for (unsigned i = 0; i < 8 && end != v.begin(); ++i) {
        const auto last = end - 1;
        if (before(*last, px)) return end;
        if (last->first == px) return last;
        end = last;
    }
    return std::lower_bound(v.begin(), end, px, before);
}

struct Top {
    uint32_t bid_px = 0, ask_px = 0;
    uint64_t bid_qty = 0, ask_qty = 0;
};

class Market {
  public:
    // Reserve the order table and level pool before replay.
    explicit Market(size_t orders_pow2 = 22, size_t levels_pow2 = 21)
        : orders_(orders_pow2) {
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
        Book& b = books_[locate];
        Side& v = side == 0 ? b.bids : b.asks;
        const auto pos = side_find(v, price, side == 0);
        uint32_t li;
        if (pos != v.end() && pos->first == price) {
            li = pos->second;
        } else {
            li = alloc_level(price);
            v.insert(pos, {price, li});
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
        const Book& b = books_[locate];
        const Side& v = side == 0 ? b.bids : b.asks;
        const auto pos = side_find(v, price, side == 0);
        return pos != v.end() && pos->first == price ? levels_[pos->second].qty : 0;
    }

    void prefetch_order(uint64_t ref) const { orders_.prefetch(ref); }
    void prefetch_book(uint16_t locate) const { __builtin_prefetch(&books_[locate]); }

    size_t live_orders() const { return orders_.size(); }
    size_t live_levels() const { return levels_.size() - free_.size(); }

    // Table growths since construction; anything but 0 was a latency stall.
    uint64_t growths() const { return orders_.growths(); }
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
        free_.push_back(li);
    }

    std::vector<Book> books_;
    std::vector<Level> levels_;
    std::vector<uint32_t> free_;
    uint32_t next_seq_ = 1;
    FlatMap<Order> orders_;
};

}  // namespace lob
