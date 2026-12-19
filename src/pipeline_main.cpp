// pipeline -- tick-to-trade replay over an ITCH 5.0 capture.
//
//   ./pipeline data/07302019.NASDAQ_ITCH50 [--threaded] [--limit N]
//              [--sample POW2] [--target SYM] [--threshold X] [--shares N]
//              [--max-order N] [--max-pos N] [--mid]
//
// Runs the full chain (parse -> book -> imbalance -> threshold -> risk ->
// match -> fill) over the capture and reports throughput plus sampled
// tick-to-trade latency percentiles. --threaded moves parsing onto a producer
// thread that feeds the strategy thread through the SPSC ring; latency is
// then reported both as compute (pop->done) and end-to-end (push->done,
// including queue wait). Default strategy follows every symbol.
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "cli.hpp"
#include "pipeline.hpp"

static void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s <itch50-file> [--threaded] [--limit N] [--sample POW2]\n"
                 "          [--lookahead MSGS] [--target SYM] [--threshold X] [--shares N]\n"
                 "          [--max-order N] [--max-pos N] [--mid]\n",
                 argv0);
    std::exit(2);
}

// The stock directory ('R') arrives in the pre-market preamble; walk frames
// until we see the symbol (or give up after max_scan messages).
static int find_locate(const std::string& path, const std::string& sym,
                       uint64_t max_scan) {
    auto m = lob::detail::map_file(path);
    if (!m.base) return -1;
    const uint8_t* p = m.base;
    const uint8_t* end = p + m.size;
    int found = -1;
    for (uint64_t n = 0; p + 2 <= end && n < max_scan && found < 0; ++n) {
        const uint16_t len = itch::be16(p);
        p += 2;
        if (p + len > end) break;
        if (p[0] == itch::StockDir) {
            std::string s(reinterpret_cast<const char*>(p + itch::off::r_stock), 8);
            s.erase(s.find_last_not_of(' ') + 1);
            if (s == sym) found = int(itch::be16(p + itch::off::locate));
        }
        p += len;
    }
    ::munmap(const_cast<uint8_t*>(m.base), m.size);
    return found;
}

static void print_hist(const char* label, const lob::LatHist& h) {
    if (h.count() == 0) {
        std::printf("%-16s (no samples)\n", label);
        return;
    }
    std::printf("%-16s p50 %" PRIu64 "  p90 %" PRIu64 "  p99 %" PRIu64
                "  p99.9 %" PRIu64 "  max %" PRIu64 " ns   (n=%" PRIu64 ")\n",
                label, h.pct(0.50), h.pct(0.90), h.pct(0.99), h.pct(0.999),
                h.max(), h.count());
}

int main(int argc, char** argv) {
    if (argc < 2) usage(argv[0]);
    std::string path = argv[1];
    uint64_t limit = ~0ull, sample = 64;
    bool threaded = false;
    unsigned lookahead = lob::kDefaultLookahead;
    std::string target_sym;
    lob::Pipeline::Config cfg;
    for (int i = 2; i < argc; ++i) {
        auto is = [&](const char* f) { return std::strcmp(argv[i], f) == 0; };
        if (is("--limit") && i + 1 < argc) lob::cli::need_int("--limit", argv[++i], limit);
        else if (is("--sample") && i + 1 < argc) lob::cli::need_int("--sample", argv[++i], sample);
        else if (is("--lookahead") && i + 1 < argc) lob::cli::need_int("--lookahead", argv[++i], lookahead);
        else if (is("--target") && i + 1 < argc) target_sym = argv[++i];
        else if (is("--threshold") && i + 1 < argc) { if (!lob::cli::parse_finite(argv[++i], cfg.threshold)) lob::cli::bad_value("--threshold", argv[i]); }
        else if (is("--shares") && i + 1 < argc) lob::cli::need_int("--shares", argv[++i], cfg.shares);
        else if (is("--max-order") && i + 1 < argc) lob::cli::need_int("--max-order", argv[++i], cfg.max_order);
        else if (is("--max-pos") && i + 1 < argc) { lob::cli::need_int("--max-pos", argv[++i], cfg.max_pos); if (cfg.max_pos < 0) lob::cli::bad_value("--max-pos", argv[i]); }
        else if (is("--mid")) cfg.mid_pricing = true;
        else if (is("--threaded")) threaded = true;
        else usage(argv[0]);
    }
    if (sample && (sample & (sample - 1)) != 0) {
        std::fprintf(stderr, "--sample must be a power of two\n");
        return 2;
    }
    if (!target_sym.empty()) {
        int loc = find_locate(path, target_sym, 10'000'000);
        if (loc < 0) {
            std::fprintf(stderr, "symbol %s not in the first 10M messages\n",
                         target_sym.c_str());
            return 1;
        }
        cfg.target = uint32_t(loc);
    }

    lob::PipelineFeed feed;
    lob::Pipeline pipe(feed.mkt, cfg);
    feed.set_listener(pipe.node);

    lob::PipeResult r =
        threaded
            ? lob::run_pipeline_file_threaded(path, feed, pipe.fills, limit, sample)
            : lob::run_pipeline_file(path, feed, pipe.fills, limit, sample, lookahead);
    if (r.msgs == 0) return 1;

    std::printf("file            %s\n", path.c_str());
    std::printf("mode            %s\n", threaded ? "threaded (SPSC ring, cap 4096)"
                                                 : "single-threaded");
    if (target_sym.empty())
        std::printf("strategy        all symbols");
    else
        std::printf("strategy        %s (locate %u)", target_sym.c_str(), cfg.target);
    std::printf("  threshold %.2f  shares %u  max-order %u  max-pos %" PRId64 "  %s\n",
                cfg.threshold, cfg.shares, cfg.max_order, cfg.max_pos,
                cfg.mid_pricing ? "mid" : "aggressive");
    std::printf("messages        %" PRIu64 "%s\n", r.msgs,
                r.truncated ? "  (TRUNCATED TAIL)" : "");
    std::printf("wall time       %.3f s\n", r.wall_s);
    std::printf("throughput      %.2f M msgs/s   %.2f GB/s\n", r.mmps(), r.gbps());
    std::printf("tick-to-trade   sampled 1/%" PRIu64 ", full chain incl. ~2x timer cost\n",
                sample);
    print_hist(threaded ? "  compute" : "  all msgs", r.lat);
    print_hist("  fill msgs", r.lat_fill);
    if (threaded) print_hist("  e2e (queue)", r.lat_e2e);

    const lob::Market& m = feed.mkt;
    std::printf("book            live orders %zu (peak %zu)  anomalies %" PRIu64
                "  table growths %" PRIu64 "\n",
                m.live_orders(), m.stat_peak_live, feed.anomalies(), m.growths());
    std::printf("intents         %" PRIu64 "   rejected  size %" PRIu64
                "  pos %" PRIu64 "  zero %" PRIu64 "\n",
                pipe.gate.stat_intents, pipe.gate.stat_rej_size,
                pipe.gate.stat_rej_pos, pipe.gate.stat_rej_zero);
    std::printf("orders          %" PRIu64 "   (%.2f%% of intents approved)\n",
                pipe.gate.approved(),
                pipe.gate.stat_intents
                    ? 100.0 * double(pipe.gate.approved()) / double(pipe.gate.stat_intents)
                    : 0.0);
    std::printf("fills           %" PRIu64 "   partial %" PRIu64
                "   shares %" PRIu64 "   notional $%.0f\n",
                pipe.fills.stat_fills, pipe.engine.stat_partial,
                pipe.fills.stat_shares, double(pipe.fills.stat_notional) / 10000.0);
    std::printf("open positions  %zu symbols at close\n", pipe.fills.open_positions());
    return 0;
}
