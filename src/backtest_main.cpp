// backtest -- one market maker, several sets of assumptions, one pass.
//
//   ./backtest data/07302019.NASDAQ_ITCH50 --symbols INTC,CSCO
//              [--latency-us 20] [--taker 30] [--rebate 20] [--limit N]
//
// The strategy is identical in every row. What changes is how honest the
// exchange simulator is, which is the point: the first row is what a naive
// backtest reports, the last is the same orders with a queue, a wire and fees.
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "cli.hpp"
#include "engine.hpp"
#include "gateway.hpp"
#include "maker.hpp"
#include "sim.hpp"

int main(int argc, char** argv) {
    const char* usage =
        "usage: backtest <itch50-file> [--symbols A,B] [--latency-us N]\n"
        "                [--taker TICKS] [--rebate TICKS] [--size N] [--max-pos N] [--limit N]\n";
    if (argc < 2) { std::fputs(usage, stderr); return 2; }
    std::string symbols = "INTC,CSCO,MU,AAPL,MSFT";
    uint64_t latency_us = 20, limit = ~0ull;
    int64_t taker = 30, rebate = 20;
    lob::QuoteMaker::Config maker;
    for (int i = 2; i < argc; ++i) {
        const char* f = argv[i];
        auto is = [&](const char* n) { return std::strcmp(f, n) == 0 && i + 1 < argc; };
        using lob::cli::need_int;
        if (is("--symbols")) symbols = argv[++i];
        else if (is("--latency-us")) need_int(f, argv[++i], latency_us);
        else if (is("--taker")) need_int(f, argv[++i], taker);
        else if (is("--rebate")) need_int(f, argv[++i], rebate);
        else if (is("--size")) need_int(f, argv[++i], maker.size);
        else if (is("--max-pos")) need_int(f, argv[++i], maker.max_position);
        else if (is("--limit")) need_int(f, argv[++i], limit);
        else { std::fputs(usage, stderr); return 2; }
    }

    // The stock directory is in the first few thousand messages.
    lob::Feed<> dir;
    if (lob::run_file(argv[1], dir, 200'000, 0).msgs == 0) return 1;
    std::vector<std::pair<std::string, uint16_t>> syms;
    for (size_t p = 0; p <= symbols.size();) {
        const size_t e = std::min(symbols.find(',', p), symbols.size());
        const std::string s = symbols.substr(p, e - p);
        const int loc = dir.locate_of(s);
        if (loc < 0) { std::fprintf(stderr, "unknown symbol '%s'\n", s.c_str()); return 1; }
        syms.emplace_back(s, uint16_t(loc));
        p = e + 1;
    }

    const uint64_t lat = latency_us * 1000;
    using lob::FillModel;
    // Every row sends its orders through the same gateway as udp_replay. The
    // first four have the order manager's limits wide open; the last uses them.
    lob::OmsLimits open;
    open.max_order_shares = lob::ouch::kMaxShares;
    open.max_position = int64_t(1) << 40;
    open.max_open_orders = open.max_orders_per_second = open.max_rejects = ~0u;
    open.collar_bps = 1'000'000;
    lob::OmsLimits real;
    real.max_order_shares = maker.size;
    real.max_position = maker.max_position;
    struct Row { std::string name; lob::SimConfig cfg; lob::OmsLimits limits; };
    const std::vector<Row> rows = {
        {"always first in line, instant, no fees", {FillModel::Touch, 0, 0, 0, 0}, open},
        {"+ real queue position", {FillModel::Queue, 0, 0, 0, 0}, open},
        {"+ " + std::to_string(latency_us) + " us each way", {FillModel::Queue, lat, lat, 0, 0}, open},
        {"+ fees and rebates", {FillModel::Queue, lat, lat, taker, rebate}, open},
        {"+ worst-case position limit", {FillModel::Queue, lat, lat, taker, rebate}, real},
    };
    using Trader = lob::Gateway<lob::QuoteMaker>;
    using Farm = lob::SimFarm<Trader>;
    Farm farm;
    for (const Row& r : rows)
        for (const auto& s : syms) farm.add(s.second, r.cfg, Trader(lob::QuoteMaker(maker), s.first, r.limits));

    lob::Feed<Farm> feed(farm);
    const lob::RunResult run = lob::run_file(argv[1], feed, limit, 0);
    std::printf("%" PRIu64 " messages in %.1f s (%.2f M/s), anomalies %" PRIu64 "\n", run.msgs,
                run.wall_s, run.mmps(), feed.anomalies());
    std::printf("quotes %u shares a side, position limit %" PRId64 ", symbols %s\n\n", maker.size,
                maker.max_position, symbols.c_str());
    std::printf("%-40s %9s %10s %12s %10s %9s\n", "assumptions", "fills", "shares",
                "P&L ($)", "fees ($)", "markout");
    std::printf("%-40s %9s %10s %12s %10s %9s\n", "", "", "", "after fees", "",
                "ticks,1s");
    size_t k = 0;
    for (const Row& r : rows) {
        uint64_t fills = 0, shares = 0, marked = 0;
        double pnl = 0, fees = 0, mark = 0;
        std::string per;
        for (const auto& s : syms) {
            const auto& sim = *farm.sims()[k++];
            const lob::Account& a = sim.account();
            const lob::Top t = feed.mkt.top(s.second);
            const double p = double(a.marked(t.bid_px, t.ask_px)) / 1e4;
            fills += a.maker_fills + a.taker_fills;
            shares += a.shares;
            pnl += p;
            fees += double(a.fees) / 1e4;
            mark += sim.avg_markout() * double(sim.markout_shares());
            marked += sim.markout_shares();
            char buf[96];
            std::snprintf(buf, sizeof buf, "   %s %.0f%s", s.first.c_str(), p,
                          a.position ? " (open)" : "");
            per += buf;
        }
        uint64_t stopped = 0, killed = 0;
        int64_t peak = 0;
        for (size_t i = k - syms.size(); i < k; ++i) {
            const auto& sim = *farm.sims()[i];
            const auto& oms = sim.strategy().oms();
            stopped += oms.refused(lob::Refusal::Position);
            killed += oms.killed() != lob::KillReason::None;
            peak = std::max(peak, sim.peak_position());
        }
        char note[96];
        std::snprintf(note, sizeof note, "   largest position %" PRId64 ", orders refused %" PRIu64 "%s",
                      peak, stopped, killed ? ", KILL SWITCH TRIPPED" : "");
        per += note;
        std::printf("%-40s %9" PRIu64 " %10" PRIu64 " %12.0f %10.0f %9.1f\n   %s\n",
                    r.name.c_str(), fills, shares, pnl, fees, marked ? mark / double(marked) : 0.0,
                    per.c_str());
    }
    return 0;
}
