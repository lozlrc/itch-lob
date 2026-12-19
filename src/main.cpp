// itchlob -- NASDAQ TotalView-ITCH 5.0 feed handler + limit order book.
//
//   ./itchlob data/07302019.NASDAQ_ITCH50 [--limit N] [--sample 64]
//             [--symbol AAPL --depth 10]
//
// Prints throughput + sampled per-message latency percentiles + book stats;
// with --symbol, dumps top-of-book depth for that name (used by the Python
// cross-checker: same --limit => byte-identical books expected).
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "cli.hpp"
#include "engine.hpp"

static void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s <itch50-file> [--limit N] [--sample POW2] "
                 "[--lookahead MSGS] [--symbol SYM] [--depth K]\n",
                 argv0);
    std::exit(2);
}

int main(int argc, char** argv) {
    if (argc < 2) usage(argv[0]);
    std::string path = argv[1];
    uint64_t limit = ~0ull, sample = 64;
    std::string symbol;
    size_t depth = 10;
    unsigned lookahead = lob::kDefaultLookahead;
    for (int i = 2; i < argc; ++i) {
        auto is = [&](const char* f) { return std::strcmp(argv[i], f) == 0; };
        if (is("--limit") && i + 1 < argc) lob::cli::need_int("--limit", argv[++i], limit);
        else if (is("--sample") && i + 1 < argc) lob::cli::need_int("--sample", argv[++i], sample);
        else if (is("--lookahead") && i + 1 < argc) lob::cli::need_int("--lookahead", argv[++i], lookahead);
        else if (is("--symbol") && i + 1 < argc) symbol = argv[++i];
        else if (is("--depth") && i + 1 < argc) lob::cli::need_int("--depth", argv[++i], depth);
        else usage(argv[0]);
    }
    if (sample && (sample & (sample - 1)) != 0) {
        std::fprintf(stderr, "--sample must be a power of two\n");
        return 2;
    }

    lob::Feed feed;
    lob::RunResult r = lob::run_file(path, feed, limit, sample, lookahead);
    if (r.msgs == 0) return 1;

    std::printf("file            %s\n", path.c_str());
    std::printf("messages        %" PRIu64 "%s\n", r.msgs,
                r.truncated ? "  (TRUNCATED TAIL)" : "");
    std::printf("wall time       %.3f s\n", r.wall_s);
    std::printf("throughput      %.2f M msgs/s   %.2f GB/s\n", r.mmps(), r.gbps());
    if (!r.lat_ns.empty()) {
        std::printf("latency/msg     p50 %u  p90 %u  p99 %u  p99.9 %u  max %u ns"
                    "   (sampled 1/%" PRIu64 ", n=%zu, incl. ~2x timer cost)\n",
                    r.pct(0.50), r.pct(0.90), r.pct(0.99), r.pct(0.999),
                    r.lat_ns.back(), sample, r.lat_ns.size());
    }

    const lob::Market& m = feed.mkt;
    auto c = [&](char t) { return feed.cnt[uint8_t(t)]; };
    std::printf("adds A/F        %" PRIu64 " / %" PRIu64 "\n", c('A'), c('F'));
    std::printf("exec E/C        %" PRIu64 " / %" PRIu64 "\n", c('E'), c('C'));
    std::printf("cancel/delete   %" PRIu64 " / %" PRIu64 "\n", c('X'), c('D'));
    std::printf("replace U       %" PRIu64 "\n", c('U'));
    std::printf("trades P/Q      %" PRIu64 " / %" PRIu64 "\n", c('P'), c('Q'));
    std::printf("live orders     %zu   (peak %zu)\n", m.live_orders(), m.stat_peak_live);
    std::printf("live levels     %zu\n", m.live_levels());
    std::printf("anomalies       unknown_ref %" PRIu64 "  over_reduce %" PRIu64
                "  zombie_lvl %" PRIu64 "  dup_ref %" PRIu64 "  bad_order %" PRIu64
                "  malformed %" PRIu64 "\n",
                m.stat_unknown_ref, m.stat_over_reduce, m.stat_zombie_level,
                m.stat_dup_ref, m.stat_bad_order, feed.stat_malformed);
    std::printf("table growths   %" PRIu64 "%s\n", m.growths(),
                m.growths() ? "   (each one stalled the feed; raise the initial size)" : "");

    if (!symbol.empty()) {
        int loc = feed.locate_of(symbol);
        if (loc < 0) {
            std::fprintf(stderr, "symbol %s not found in stock directory\n",
                         symbol.c_str());
            return 1;
        }
        std::printf("DEPTH %s after %" PRIu64 " msgs\n", symbol.c_str(), r.msgs);
        for (auto& [px, qty] : m.depth(uint16_t(loc), 0, depth))
            std::printf("B %.4f %" PRIu64 "\n", px / 10000.0, qty);
        for (auto& [px, qty] : m.depth(uint16_t(loc), 1, depth))
            std::printf("A %.4f %" PRIu64 "\n", px / 10000.0, qty);
    }
    return 0;
}
