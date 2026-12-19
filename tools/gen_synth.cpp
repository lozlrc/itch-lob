// gen_synth -- writes a framed, lifecycle-consistent synthetic ITCH-5.0 file.
//
//   ./genitch out.bin <n_msgs> [n_symbols=512] [seed=1]
//
// Purpose: benchmark the engine before the multi-GB NASDAQ capture finishes
// downloading, and stress the exact structures real data stresses (order-map
// churn, level create/destroy). Message mix approximates a real day:
// adds ~27%, deletes ~20%, executes ~9%, cancels ~5%, replaces ~14%,
// non-book trades/noise ~25%. Every E/X/D/U targets a genuinely live order,
// so book invariants hold and end-of-run stats are meaningful.
// Synthetic numbers are NOT a substitute for the real capture -- real feeds
// have burstier symbol locality -- but the structures exercised are identical.
#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

static void wbe16(uint8_t* p, uint16_t v) { v = __builtin_bswap16(v); std::memcpy(p, &v, 2); }
static void wbe32(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); std::memcpy(p, &v, 4); }
static void wbe64(uint8_t* p, uint64_t v) { v = __builtin_bswap64(v); std::memcpy(p, &v, 8); }

struct Live { uint64_t ref; uint32_t shares; uint16_t locate; };

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: %s out.bin n_msgs [n_symbols] [seed]\n", argv[0]); return 2; }
    const char* out = argv[1];
    const uint64_t n_msgs = std::strtoull(argv[2], nullptr, 10);
    const int n_sym = argc > 3 ? std::atoi(argv[3]) : 512;
    const uint64_t seed = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 1;

    FILE* fp = std::fopen(out, "wb");
    if (!fp) { std::perror("fopen"); return 1; }
    std::vector<uint8_t> buf(1 << 22);
    size_t w = 0;
    auto flush = [&] { std::fwrite(buf.data(), 1, w, fp); w = 0; };
    auto frame = [&](const uint8_t* m, uint16_t len) {
        if (w + len + 2 > buf.size()) flush();
        buf[w] = uint8_t(len >> 8); buf[w + 1] = uint8_t(len & 0xff);
        std::memcpy(&buf[w + 2], m, len);
        w += len + 2;
    };

    std::mt19937_64 rng(seed);
    auto rnd = [&](uint64_t n) { return rng() % n; };

    uint8_t m[64];
    // stock directory
    for (int s = 0; s < n_sym; ++s) {
        std::memset(m, ' ', 39); m[0] = 'R'; wbe16(m + 1, uint16_t(s + 1));
        char sym[16]; std::snprintf(sym, sizeof sym, "SY%04d", s);
        std::memcpy(m + 11, sym, 6);
        frame(m, 39);
    }

    std::vector<uint32_t> mid(n_sym);
    for (auto& px : mid) px = 100000 + uint32_t(rnd(3000000));   // $10 .. $310
    std::vector<Live> live;
    live.reserve(1 << 23);
    uint64_t next_ref = 1;
    // Build a realistic STANDING book: real mornings carry millions of live
    // orders, which is what actually pressures the order map (cache misses,
    // growth rehashes). Until the pool reaches target, adds dominate.
    const size_t target = size_t(std::min<uint64_t>(3000000, n_msgs / 15));

    for (uint64_t i = 0; i < n_msgs; ++i) {
        uint64_t roll = rnd(100);
        if (live.size() < target && roll < 55) roll = 0;   // force add phase
        // zipf-ish symbol activity: half the flow in 1/8 of the names
        const uint16_t s = uint16_t(rnd(2) ? rnd(n_sym / 8) : rnd(n_sym));
        const uint16_t locate = s + 1;
        if (roll < 27 || live.empty()) {                        // A: add
            const uint32_t sh = uint32_t(100 * (1 + rnd(10)));
            std::memset(m, 0, 36); m[0] = 'A'; wbe16(m + 1, locate);
            wbe64(m + 11, next_ref);
            m[19] = rnd(2) ? 'B' : 'S';
            wbe32(m + 20, sh);
            std::memset(m + 24, ' ', 8);
            const int off = int(rnd(200)) - 100;                // +-100 ticks
            wbe32(m + 32, uint32_t(int64_t(mid[s]) + off * 100));
            frame(m, 36);
            live.push_back({next_ref++, sh, locate});
        } else if (roll < 47) {                                 // D: delete
            const size_t k = rnd(live.size());
            std::memset(m, 0, 19); m[0] = 'D'; wbe16(m + 1, live[k].locate);
            wbe64(m + 11, live[k].ref);
            frame(m, 19);
            live[k] = live.back(); live.pop_back();
        } else if (roll < 56) {                                 // E: full execute
            const size_t k = rnd(live.size());
            std::memset(m, 0, 31); m[0] = 'E'; wbe16(m + 1, live[k].locate);
            wbe64(m + 11, live[k].ref);
            wbe32(m + 19, live[k].shares);                      // exact remaining
            frame(m, 31);
            live[k] = live.back(); live.pop_back();
        } else if (roll < 61) {                                 // X: partial cancel
            const size_t k = rnd(live.size());
            if (live[k].shares > 50) {
                std::memset(m, 0, 23); m[0] = 'X'; wbe16(m + 1, live[k].locate);
                wbe64(m + 11, live[k].ref);
                wbe32(m + 19, 50);
                frame(m, 23);
                live[k].shares -= 50;
            } else {                                            // too small: delete
                std::memset(m, 0, 19); m[0] = 'D'; wbe16(m + 1, live[k].locate);
                wbe64(m + 11, live[k].ref);
                frame(m, 19);
                live[k] = live.back(); live.pop_back();
            }
        } else if (roll < 75) {                                 // U: replace
            const size_t k = rnd(live.size());
            const uint16_t loc = live[k].locate;
            const uint32_t sh = uint32_t(100 * (1 + rnd(10)));
            std::memset(m, 0, 35); m[0] = 'U'; wbe16(m + 1, loc);
            wbe64(m + 11, live[k].ref); wbe64(m + 19, next_ref);
            wbe32(m + 27, sh);
            const int off = int(rnd(200)) - 100;
            wbe32(m + 31, uint32_t(int64_t(mid[loc - 1]) + off * 100));
            frame(m, 35);
            live[k].ref = next_ref++;
            live[k].shares = sh;
        } else {                                                // P: non-book trade
            std::memset(m, 0, 44); m[0] = 'P'; wbe16(m + 1, locate);
            m[19] = 'B'; wbe32(m + 20, 100); std::memset(m + 24, ' ', 8);
            wbe32(m + 32, mid[s]);
            frame(m, 44);
        }
    }
    flush();
    std::fclose(fp);
    std::fprintf(stderr, "wrote %" PRIu64 " msgs, %zu live orders at end\n",
                 n_msgs, live.size());
    return 0;
}
