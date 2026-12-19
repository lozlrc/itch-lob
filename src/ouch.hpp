// OUCH 4.2, Nasdaq's order-entry messages: the subset a plain limit-order
// strategy needs, both directions, so the simulator can play the exchange.
// Offsets and lengths are from the published specification.
//
// Not here: SoupBinTCP, the login/heartbeat/sequencing session OUCH runs over.
#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>

#include "itch.hpp"
#include "mold.hpp"  // put_be

namespace lob::ouch {

constexpr uint32_t kMaxPrice = 1'999'999'900;  // $199,999.9900
constexpr uint32_t kMaxShares = 999'999;
constexpr uint32_t kIoc = 0, kMarketHours = 99'998;

// Order tokens are 14 characters and unique for the day. We use the order id
// in decimal, zero padded, so either side can turn one into the other.
constexpr size_t kToken = 14;
inline void put_token(uint8_t* p, uint64_t id) {
    for (int i = int(kToken) - 1; i >= 0; --i) { p[i] = uint8_t('0' + id % 10); id /= 10; }
}
inline std::optional<uint64_t> get_token(const uint8_t* p) {
    uint64_t id = 0;
    for (size_t i = 0; i < kToken; ++i) {
        if (p[i] < '0' || p[i] > '9') return std::nullopt;
        id = id * 10 + uint64_t(p[i] - '0');
    }
    return id;
}

// ---- to the exchange --------------------------------------------------------
struct Enter {
    uint64_t id;
    uint8_t side;  // 0 buy, 1 sell
    uint32_t shares, price, time_in_force;
    char stock[8];
    char display;  // 'Y' normal, 'P' post-only
};
using EnterBytes = std::array<uint8_t, 49>;
using CancelBytes = std::array<uint8_t, 19>;

inline EnterBytes encode(const Enter& o) {
    EnterBytes b{};
    b[0] = 'O';
    put_token(&b[1], o.id);
    b[15] = o.side == 0 ? 'B' : 'S';
    mold::put_be(&b[16], o.shares, 4);
    std::memcpy(&b[20], o.stock, 8);
    mold::put_be(&b[28], o.price, 4);
    mold::put_be(&b[32], o.time_in_force, 4);
    std::memset(&b[36], ' ', 4);  // firm: the account's default
    b[40] = uint8_t(o.display);
    b[41] = 'P';                  // principal
    b[42] = 'N';                  // not an intermarket sweep
    mold::put_be(&b[43], 0, 4);   // no minimum quantity
    b[47] = 'N';                  // continuous market, no cross
    b[48] = ' ';
    return b;
}
// `keep` is the total the order may still reach INCLUDING what already
// executed; 0 cancels whatever is left.
inline CancelBytes encode_cancel(uint64_t id, uint32_t keep = 0) {
    CancelBytes b{};
    b[0] = 'X';
    put_token(&b[1], id);
    mold::put_be(&b[15], keep, 4);
    return b;
}
inline std::optional<Enter> decode_enter(const uint8_t* p, size_t n) {
    if (n != 49 || p[0] != 'O' || (p[15] != 'B' && p[15] != 'S')) return std::nullopt;
    const auto id = get_token(p + 1);
    if (!id) return std::nullopt;
    Enter o{*id, uint8_t(p[15] == 'S'), itch::be32(p + 16), itch::be32(p + 28),
            itch::be32(p + 32), {}, char(p[40])};
    std::memcpy(o.stock, p + 20, 8);
    if (o.shares == 0 || o.shares > kMaxShares || o.price == 0 || o.price > kMaxPrice)
        return std::nullopt;
    return o;
}
inline std::optional<uint64_t> decode_cancel(const uint8_t* p, size_t n) {
    return n == 19 && p[0] == 'X' ? get_token(p + 1) : std::nullopt;
}

// ---- from the exchange ------------------------------------------------------
struct Reply {
    char type;  // 'A' accepted, 'E' executed, 'C' canceled, 'J' rejected
    uint64_t ts, id;
    uint32_t shares = 0, price = 0;
    char detail = ' ';  // liquidity flag, cancel reason or reject reason
};
struct ReplyBytes { std::array<uint8_t, 66> data{}; size_t size = 0; };

inline ReplyBytes encode(const Reply& r, uint64_t match_or_ref = 0) {
    ReplyBytes b;
    uint8_t* p = b.data.data();
    p[0] = uint8_t(r.type);
    mold::put_be(p + 1, r.ts, 8);
    put_token(p + 9, r.id);
    switch (r.type) {
        case 'A':
            std::memset(p + 23, ' ', 43);
            mold::put_be(p + 24, r.shares, 4);
            mold::put_be(p + 36, r.price, 4);
            mold::put_be(p + 40, 0, 4);
            mold::put_be(p + 49, match_or_ref, 8);
            mold::put_be(p + 59, 0, 4);
            p[64] = 'L';
            b.size = 66;
            break;
        case 'E':
            mold::put_be(p + 23, r.shares, 4);
            mold::put_be(p + 27, r.price, 4);
            p[31] = uint8_t(r.detail);
            mold::put_be(p + 32, match_or_ref, 8);
            b.size = 40;
            break;
        case 'C':
            mold::put_be(p + 23, r.shares, 4);
            p[27] = uint8_t(r.detail);
            b.size = 28;
            break;
        default:
            p[23] = uint8_t(r.detail);
            b.size = 24;
    }
    return b;
}
inline std::optional<Reply> decode_reply(const uint8_t* p, size_t n) {
    if (n == 0) return std::nullopt;
    const size_t want = p[0] == 'A' ? 66 : p[0] == 'E' ? 40 : p[0] == 'C' ? 28 : p[0] == 'J' ? 24 : 0;
    if (want == 0 || n != want) return std::nullopt;
    const auto id = get_token(p + 9);
    if (!id) return std::nullopt;
    Reply r{char(p[0]), itch::be64(p + 1), *id};
    switch (r.type) {
        case 'A': r.shares = itch::be32(p + 24); r.price = itch::be32(p + 36); r.detail = char(p[64]); break;
        case 'E': r.shares = itch::be32(p + 23); r.price = itch::be32(p + 27); r.detail = char(p[31]); break;
        case 'C': r.shares = itch::be32(p + 23); r.detail = char(p[27]); break;
        default:  r.detail = char(p[23]);
    }
    return r;
}

}  // namespace lob::ouch
