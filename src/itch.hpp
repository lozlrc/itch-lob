// ITCH 5.0 wire format: byte offsets, big-endian readers, message sizes.
//
// NASDAQ TotalView-ITCH 5.0 is a big-endian binary feed. In the daily capture
// files each message is framed as [u16 length | message], and every message
// starts with a 1-byte type followed by a common header:
//   stock_locate u16 @1, tracking u16 @3, timestamp u48 @5  (nanos since midnight)
//
// We parse with explicit offsets + memcpy (no packed structs): memcpy is the
// only strictly-aliasing-safe way to read unaligned wire data, and compilers
// lower it to a single load + byte-swap.
#pragma once

#include <cstdint>
#include <cstring>

namespace itch {

inline uint16_t be16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return __builtin_bswap16(v);
}
inline uint32_t be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
inline uint64_t be48(const uint8_t* p) {  // timestamps are 6 bytes
    uint64_t v = 0;
    std::memcpy(reinterpret_cast<uint8_t*>(&v) + 2, p, 6);
    return __builtin_bswap64(v);
}
inline uint64_t be64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return __builtin_bswap64(v);
}

// Message types (subset that mutates the book is handled; the rest are counted).
enum Type : uint8_t {
    SystemEvent   = 'S',
    StockDir      = 'R',
    TradingAction = 'H',
    AddOrder      = 'A',
    AddOrderMPID  = 'F',
    Executed      = 'E',
    ExecutedPx    = 'C',
    Cancel        = 'X',
    Delete        = 'D',
    Replace       = 'U',
    Trade         = 'P',
    CrossTrade    = 'Q',
};

// Field offsets (byte 0 = type char).
namespace off {
constexpr int locate    = 1;
constexpr int timestamp = 5;
// A / F
constexpr int a_ref    = 11;
constexpr int a_side   = 19;
constexpr int a_shares = 20;
constexpr int a_stock  = 24;
constexpr int a_price  = 32;
// E / C
constexpr int e_ref    = 11;
constexpr int e_shares = 19;
// X
constexpr int x_ref    = 11;
constexpr int x_shares = 19;
// D
constexpr int d_ref = 11;
// U
constexpr int u_orig   = 11;
constexpr int u_new    = 19;
constexpr int u_shares = 27;
constexpr int u_price  = 31;
// R
constexpr int r_stock = 11;
// H
constexpr int h_state = 19;  // 'T' trading, 'H' halted, 'P' paused, 'Q' quote-only
}  // namespace off

// Shortest valid length per type the engine reads fields from; 1 for types it
// only counts. A message shorter than this must not reach the decoder: every
// field read below is an unchecked load at a fixed offset.
inline constexpr uint16_t min_len(uint8_t type) {
    switch (type) {
        case AddOrder:     return 36;
        case AddOrderMPID: return 40;
        case Executed:     return 31;
        case ExecutedPx:   return 36;
        case Cancel:       return 23;
        case Delete:       return 19;
        case Replace:      return 35;
        case StockDir:     return 39;
        case TradingAction: return 25;
        default:           return 1;
    }
}

}  // namespace itch
