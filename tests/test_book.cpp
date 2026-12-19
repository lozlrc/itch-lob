// Unit tests: FlatMap (incl. backward-shift deletion under heavy collision),
// Market book semantics, and wire-format offsets via hand-built big-endian
// messages pushed through Feed::handle. Built with ASan+UBSan (see Makefile).
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "book.hpp"
#include "engine.hpp"
#include "flat_hash.hpp"

// ---- big-endian writers (test-only) ---------------------------------------
static void wbe16(uint8_t* p, uint16_t v) { v = __builtin_bswap16(v); std::memcpy(p, &v, 2); }
static void wbe32(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); std::memcpy(p, &v, 4); }
static void wbe64(uint8_t* p, uint64_t v) { v = __builtin_bswap64(v); std::memcpy(p, &v, 8); }

static std::vector<uint8_t> msg_R(uint16_t locate, const char* sym) {
    std::vector<uint8_t> m(39, ' ');
    m[0] = 'R'; wbe16(&m[1], locate);
    std::memcpy(&m[11], sym, std::strlen(sym));
    return m;
}
static std::vector<uint8_t> msg_A(uint64_t ref, uint16_t locate, char side,
                                  uint32_t shares, uint32_t price) {
    std::vector<uint8_t> m(36, 0);
    m[0] = 'A'; wbe16(&m[1], locate); wbe64(&m[11], ref);
    m[19] = uint8_t(side); wbe32(&m[20], shares);
    std::memset(&m[24], ' ', 8); wbe32(&m[32], price);
    return m;
}
static std::vector<uint8_t> msg_E(uint64_t ref, uint16_t locate, uint32_t shares) {
    std::vector<uint8_t> m(31, 0);
    m[0] = 'E'; wbe16(&m[1], locate); wbe64(&m[11], ref); wbe32(&m[19], shares);
    return m;
}
static std::vector<uint8_t> msg_X(uint64_t ref, uint16_t locate, uint32_t shares) {
    std::vector<uint8_t> m(23, 0);
    m[0] = 'X'; wbe16(&m[1], locate); wbe64(&m[11], ref); wbe32(&m[19], shares);
    return m;
}
static std::vector<uint8_t> msg_D(uint64_t ref, uint16_t locate) {
    std::vector<uint8_t> m(19, 0);
    m[0] = 'D'; wbe16(&m[1], locate); wbe64(&m[11], ref);
    return m;
}
static std::vector<uint8_t> msg_U(uint64_t orig, uint64_t nref, uint16_t locate,
                                  uint32_t shares, uint32_t price) {
    std::vector<uint8_t> m(35, 0);
    m[0] = 'U'; wbe16(&m[1], locate); wbe64(&m[11], orig); wbe64(&m[19], nref);
    wbe32(&m[27], shares); wbe32(&m[31], price);
    return m;
}

// ---- FlatMap ----------------------------------------------------------------
static void test_flatmap() {
    FlatMap<uint64_t> m(4);  // tiny: force collisions + growth
    const uint64_t N = 20000;
    for (uint64_t k = 1; k <= N; ++k) m.insert(k, k * 7);
    assert(m.size() == N);
    for (uint64_t k = 1; k <= N; ++k) { auto* v = m.find(k); assert(v && *v == k * 7); }
    for (uint64_t k = 2; k <= N; k += 2) assert(m.erase(k));      // drop evens
    assert(m.size() == N / 2);
    for (uint64_t k = 1; k <= N; ++k) {
        auto* v = m.find(k);
        if (k % 2) { assert(v && *v == k * 7); } else { assert(!v); }
    }
    assert(!m.erase(123456789));                                   // absent
    for (uint64_t k = 2; k <= N; k += 2) m.insert(k, k);           // reinsert
    for (uint64_t k = 1; k <= N; ++k) assert(m.find(k));
    std::puts("flatmap ............ ok");
}

// ---- Market semantics --------------------------------------------------------
static void test_market() {
    lob::Market m;
    // two bids on one level, one better ask
    m.add(1, 42, 0, 100, 2094500);
    m.add(2, 42, 0, 50, 2094500);
    m.add(3, 42, 0, 200, 2094000);
    m.add(4, 42, 1, 75, 2095000);
    auto t = m.top(42);
    assert(t.bid_px == 2094500 && t.bid_qty == 150);
    assert(t.ask_px == 2095000 && t.ask_qty == 75);
    assert(m.live_orders() == 4 && m.live_levels() == 3);

    m.reduce(1, 40);                                   // partial exec
    assert(m.top(42).bid_qty == 110);
    m.reduce(1, 60);                                   // fills order 1
    assert(m.top(42).bid_qty == 50 && m.live_orders() == 3);
    m.remove(2);                                       // delete -> level dies
    t = m.top(42);
    assert(t.bid_px == 2094000 && t.bid_qty == 200);   // best fell to next level
    assert(m.live_levels() == 2);

    m.replace(3, 30, 200, 2093500);                    // replace to worse price
    t = m.top(42);
    assert(t.bid_px == 2093500 && t.bid_qty == 200);
    assert(m.stat_replaces == 1);

    m.reduce(999, 10);                                 // unknown ref -> anomaly
    assert(m.stat_unknown_ref == 1);
    m.reduce(30, 500);                                 // over-reduce clamps
    assert(m.stat_over_reduce == 1 && m.live_orders() == 1);

    auto d = m.depth(42, 1, 5);
    assert(d.size() == 1 && d[0].first == 2095000 && d[0].second == 75);
    std::puts("market ............. ok");
}

// ---- wire offsets through Feed::handle ---------------------------------------
static void test_wire() {
    lob::Feed f;
    auto push = [&](const std::vector<uint8_t>& m) { f.handle(m.data(), m.size()); };
    push(msg_R(7, "AAPL"));
    assert(f.locate_of("AAPL") == 7);
    push(msg_A(100, 7, 'B', 300, 1500000));
    push(msg_A(101, 7, 'S', 120, 1501000));
    auto t = f.mkt.top(7);
    assert(t.bid_px == 1500000 && t.bid_qty == 300);
    assert(t.ask_px == 1501000 && t.ask_qty == 120);
    push(msg_E(100, 7, 100));
    assert(f.mkt.top(7).bid_qty == 200);
    push(msg_X(100, 7, 50));
    assert(f.mkt.top(7).bid_qty == 150);
    push(msg_U(101, 102, 7, 80, 1500500));            // ask replaced tighter
    t = f.mkt.top(7);
    assert(t.ask_px == 1500500 && t.ask_qty == 80);
    push(msg_D(100, 7));
    assert(f.mkt.top(7).bid_qty == 0 && f.mkt.top(7).bid_px == 0);
    std::puts("wire offsets ....... ok");
}

// ---- framing through run_file -------------------------------------------------
static void test_framing() {
    std::vector<uint8_t> buf;
    auto frame = [&](const std::vector<uint8_t>& m) {
        buf.push_back(uint8_t(m.size() >> 8));
        buf.push_back(uint8_t(m.size() & 0xff));
        buf.insert(buf.end(), m.begin(), m.end());
    };
    frame(msg_R(9, "TSLA"));
    frame(msg_A(500, 9, 'B', 10, 100000));
    frame(msg_A(501, 9, 'S', 20, 101000));
    buf.push_back(0x00);  // truncated tail: half a length prefix
    const char* path = "build/framing_test.bin";
    FILE* fp = std::fopen(path, "wb");
    assert(fp);
    std::fwrite(buf.data(), 1, buf.size(), fp);
    std::fclose(fp);

    lob::Feed f;
    auto r = lob::run_file(path, f, ~0ull, 2);
    assert(r.msgs == 3 && r.truncated);
    auto t = f.mkt.top(9);
    assert(t.bid_px == 100000 && t.ask_px == 101000);
    std::puts("framing ............ ok");
}

int main() {
    test_flatmap();
    test_market();
    test_wire();
    test_framing();
    std::puts("ALL TESTS PASSED");
    return 0;
}
