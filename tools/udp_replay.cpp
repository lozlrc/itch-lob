// udp_replay -- the whole system over a network that loses packets.
//
//   ./udp_replay data/07302019.NASDAQ_ITCH50 [--limit 20000000] [--loss 1.0]
//                [--reorder 1.0] [--symbols INTC,CSCO] [--pull-quotes]
//
//   sender ---- line A ---+
//          ---- line B ---+--> Receiver -> book -> market maker -> order manager
//   re-request server <---+                    <-- OUCH bytes --> simulated exchange
//
// Both lines lose and reorder packets at random, independently. The same
// capture is then replayed straight from the file, and the two runs must end
// with the same book, the same trades and the same P&L to the last tick.
//
// --pull-quotes trades the way a live system must: when a hole stays open or the
// line goes quiet, every order is pulled until the feed is whole. That depends on
// real time, so then only the book has to match, not the trades.
//
// Unicast loopback, not multicast. The sender waits when it gets too far ahead
// of the receiver, which a real exchange would not do; without that this would
// mostly measure how fast the kernel can throw packets away.
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "../src/cli.hpp"
#include "../src/gateway.hpp"
#include "../src/maker.hpp"
#include "../src/mold.hpp"
#include "../src/pipeline.hpp"

namespace {
using namespace lob;
constexpr size_t kPayload = 1400;
constexpr char kSession[11] = "REPLAY0001";

struct Socket {
    int fd = -1;
    sockaddr_in addr{};
    Socket() {
        fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t n = sizeof addr;
        int size = 4 << 20;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
        if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&addr), n) != 0 ||
            ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &n) != 0) {
            std::perror("socket");
            std::exit(1);
        }
    }
    ~Socket() { ::close(fd); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    void send_to(const Socket& to, const std::vector<uint8_t>& b) const {
        ::sendto(fd, b.data(), b.size(), 0, reinterpret_cast<const sockaddr*>(&to.addr), sizeof to.addr);
    }
};

// The capture, addressable by sequence number (message 1 is the first).
struct Capture {
    const uint8_t *base, *end;
    uint64_t count = 0;
    std::vector<uint64_t> every64;  // file offset of messages 1, 65, 129, ...
    Capture(const uint8_t* b, size_t size, uint64_t limit) : base(b), end(b + size) {
        const uint8_t* p = b;
        for (; end - p >= 2 && count < limit; ++count) {
            const size_t len = itch::be16(p);
            if (size_t(end - p - 2) < len) break;
            if (count % 64 == 0) every64.push_back(uint64_t(p - base));
            p += 2 + len;
        }
    }
    const uint8_t* at(uint64_t seq) const {
        const uint8_t* p = base + every64[(seq - 1) / 64];
        for (uint64_t i = (seq - 1) % 64; i; --i) p += 2 + itch::be16(p);
        return p;
    }
    // One packet from `seq`: at most `want` messages, only as many as fit.
    uint16_t pack(std::vector<uint8_t>& out, const uint8_t*& p, uint64_t seq, uint64_t want) const {
        out.resize(mold::kHeader);
        uint16_t n = 0;
        while (n < want && seq + n <= count) {
            const size_t block = 2 + size_t(itch::be16(p));
            if (out.size() + block > kPayload) break;
            out.insert(out.end(), p, p + block);
            p += block;
            ++n;
        }
        mold::write_header(out.data(), kSession, seq, n);
        return n;
    }
};

uint64_t digest(const Market& m) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    for (uint32_t l = 0; l < 65536; ++l)
        for (uint8_t s = 0; s < 2; ++s)
            m.walk(uint16_t(l), s, [&](uint32_t px, uint64_t q) { mix(l * 2 + s); mix(px); mix(q); return true; });
    return h;
}

using Trader = Gateway<QuoteMaker>;
template <class S>
void print_accounts(const char* label, const SimFarm<S>& farm, const Market& m) {
    std::printf("%s", label);
    for (const auto& s : farm.sims()) {
        const Account& a = s->account();
        const Top t = m.top(s->locate());
        std::printf("  [%" PRIu64 " fills, pos %" PRId64 ", $%.4f]", a.maker_fills + a.taker_fills,
                    a.position, double(a.marked(t.bid_px, t.ask_px)) / 1e4);
    }
    std::printf("\n");
}
}  // namespace

int main(int argc, char** argv) {
    uint64_t limit = 20'000'000;
    double loss = 1.0, reorder = 1.0;
    bool pull = false;
    std::string symbols = "INTC,CSCO,MU";
    if (argc < 2) { std::fprintf(stderr, "usage: %s <itch50-file> [--limit N] [--loss PCT] [--reorder PCT] [--symbols A,B] [--pull-quotes]\n", argv[0]); return 2; }
    for (int i = 2; i < argc; ++i) {
        const std::string f = argv[i];
        if (f == "--pull-quotes") { pull = true; continue; }
        if (i + 1 >= argc) cli::bad_value(f.c_str(), "");
        if (f == "--limit") cli::need_int("--limit", argv[++i], limit);
        else if (f == "--symbols") symbols = argv[++i];
        else if (f == "--loss" || f == "--reorder") {
            double& d = f == "--loss" ? loss : reorder;
            if (!cli::parse_finite(argv[++i], d) || d < 0 || d > 90) cli::bad_value(f.c_str(), argv[i]);
        } else cli::bad_value(f.c_str(), "unknown option");
    }
    const auto file = detail::map_file(argv[1]);
    if (!file.base) return 1;
    const Capture cap(file.base, file.size, limit);

    Feed<> dir;
    run_file(argv[1], dir, 200'000, 0);
    const SimConfig sim{FillModel::Queue, 20'000, 20'000, 30, 20};
    OmsLimits limits;
    limits.max_orders_per_second = ~0u;  // same orders as the direct run
    limits.max_open_orders = ~0u;
    limits.max_position = 1'000'000;
    SimFarm<Trader> farm;
    SimFarm<QuoteMaker> direct;
    for (size_t p = 0; p <= symbols.size();) {
        const size_t e = std::min(symbols.find(',', p), symbols.size());
        const std::string s = symbols.substr(p, e - p);
        const int loc = dir.locate_of(s);
        if (loc < 0) { std::fprintf(stderr, "unknown symbol '%s'\n", s.c_str()); return 1; }
        farm.add(uint16_t(loc), sim, Trader(QuoteMaker(QuoteMaker::Config{}), s, limits));
        direct.add(uint16_t(loc), sim, QuoteMaker(QuoteMaker::Config{}));
        p = e + 1;
    }

    Socket line[2], rerequest, exchange;
    std::atomic<uint64_t> received{1};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> lost{0}, swapped{0}, sent{0}, served{0};

    std::thread sender([&] {
        std::mt19937_64 rng(7);
        auto hit = [&](double pct) { return double(rng() % 1'000'000) < pct * 10'000; };
        std::vector<uint8_t> pkt, held[2];
        const uint8_t* p = cap.at(1);
        for (uint64_t seq = 1; seq <= cap.count;) {
            while (seq > received.load(std::memory_order_relaxed) + 20'000 && !stop) std::this_thread::yield();
            seq += cap.pack(pkt, p, seq, 0xFFFE);
            for (int l = 0; l < 2; ++l) {
                ++sent;
                if (hit(loss)) { ++lost; continue; }
                if (held[l].empty() && hit(reorder)) { held[l] = pkt; ++swapped; continue; }
                exchange.send_to(line[l], pkt);
                if (!held[l].empty()) { exchange.send_to(line[l], held[l]); held[l].clear(); }
            }
        }
        std::vector<uint8_t> eos(mold::kHeader);
        mold::write_header(eos.data(), kSession, cap.count + 1, mold::kEndOfSession);
        while (!stop) {
            for (auto& l : line) exchange.send_to(l, eos);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    std::thread server([&] {
        std::vector<uint8_t> pkt;
        uint8_t q[64];
        while (!stop) {
            pollfd f{rerequest.fd, POLLIN, 0};
            if (::poll(&f, 1, 5) <= 0) continue;
            sockaddr_in from{};
            socklen_t n = sizeof from;
            if (::recvfrom(rerequest.fd, q, sizeof q, 0, reinterpret_cast<sockaddr*>(&from), &n) != long(mold::kHeader)) continue;
            const uint64_t seq = itch::be64(q + 10);
            if (seq == 0 || seq > cap.count) continue;
            const uint8_t* p = cap.at(seq);
            cap.pack(pkt, p, seq, itch::be16(q + 18));
            ++served;
            ::sendto(rerequest.fd, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr*>(&from), n);
        }
    });

    Feed<SimFarm<Trader>> feed(farm);
    mold::Receiver rx;
    uint8_t buf[2048];
    const uint64_t t0 = now_ns();
    uint64_t gap_ns = 0, gap_from = 0, feed_ts = 0, pulls = 0;
    bool stale = false;
    while (!rx.finished()) {
        pollfd f[2] = {{line[0].fd, POLLIN, 0}, {line[1].fd, POLLIN, 0}};
        ::poll(f, 2, 1);
        for (bool more = true; more;) {
            more = false;
            for (auto& l : line) {
                const long n = ::recv(l.fd, buf, sizeof buf, MSG_DONTWAIT);
                if (n < 0) continue;
                more = true;
                rx.on_packet(buf, size_t(n), now_ns(), [&](const uint8_t* m, size_t len) {
                    if (len >= 11) feed_ts = itch::be48(m + itch::off::timestamp);
                    feed.handle(m, len);
                });
            }
            const uint64_t now = now_ns();
            if (rx.gap() && !gap_from) gap_from = now;
            if (!rx.gap() && gap_from) { gap_ns += now - gap_from; gap_from = 0; }
            if (pull && rx.stale(now) != stale) {
                stale = !stale;
                pulls += stale;
                farm.on_feed_stale(stale, feed_ts);
            }
            if (const auto r = rx.poll(now)) {
                std::vector<uint8_t> q(mold::kHeader);
                mold::write_header(q.data(), rx.session().c_str(), r->seq, r->count);
                line[0].send_to(rerequest, q);  // replies come back on line A's socket
            }
            received.store(rx.next_seq(), std::memory_order_relaxed);
        }
    }
    const double secs = double(now_ns() - t0) / 1e9;
    stop = true;
    sender.join();
    server.join();
    farm.finish(feed.mkt);

    Feed<SimFarm<QuoteMaker>> plain(direct);
    run_file(argv[1], plain, cap.count, 0);
    direct.finish(plain.mkt);

    const auto& st = rx.stats();
    std::printf("messages        %" PRIu64 " in %.2f s over UDP (%.2f M/s)\n", st.delivered, secs, double(st.delivered) / secs / 1e6);
    std::printf("sender          %" PRIu64 " packets on two lines, %" PRIu64 " dropped, %" PRIu64 " sent late\n",
                sent.load(), lost.load(), swapped.load());
    std::printf("receiver        %" PRIu64 " packets, %" PRIu64 " duplicates thrown away, %" PRIu64 " gaps, %" PRIu64
                " re-requests (%" PRIu64 " served), behind %.2f%% of the time\n",
                st.packets, st.duplicate_packets, st.gaps, st.requests, served.load(), 100.0 * double(gap_ns) / 1e9 / secs);
    uint64_t bytes = 0, orders = 0;
    bool same = digest(feed.mkt) == digest(plain.mkt) && feed.anomalies() == 0;
    for (size_t i = 0; i < farm.sims().size(); ++i) {
        auto& g = farm.sims()[i]->strategy();
        const Account &a = farm.sims()[i]->account(), &b = direct.sims()[i]->account();
        bytes += g.bytes_out();
        orders += g.oms().sent();
        if (pull) continue;
        same = same && a.cash == b.cash && a.fees == b.fees && a.position == b.position && a.shares == b.shares &&
               g.oms().position() == a.position && g.oms().killed() == KillReason::None;
    }
    std::printf("orders          %" PRIu64 " sent, %.1f MB of OUCH\n", orders, double(bytes) / 1e6);
    print_accounts("over UDP       ", farm, feed.mkt);
    print_accounts("from the file  ", direct, plain.mkt);
    if (pull) std::printf("stale feed      quotes pulled %" PRIu64 " times\n", pulls);
    std::printf("%s\n", !same ? "MISMATCH" : pull ? "IDENTICAL: same book" : "IDENTICAL: same book, same fills, same P&L");
    return same ? 0 : 1;
}
