// MoldUDP64 receiver: directed cases, then random loss, duplication and
// reordering on two lines plus a lossy re-request path.
#include <cassert>
#include <cstdio>
#include <deque>
#include <memory>
#include <random>

#include "mold.hpp"

using namespace lob::mold;
using Bytes = std::vector<uint8_t>;
static const char S[11] = "SESSION001";

// message i is its own number, with a length that varies (including zero)
static Bytes body(uint64_t i) { Bytes b(i % 7 == 0 ? 0 : 8 + i % 5, uint8_t(i)); if (b.size() >= 8) put_be(b.data(), i, 8); return b; }
static Bytes packet(uint64_t seq, uint16_t count, const char* session = S) {
    Bytes p(kHeader);
    write_header(p.data(), session, seq, count);
    if (count == kEndOfSession) return p;
    for (uint64_t i = seq; i < seq + count; ++i) {
        const Bytes b = body(i);
        uint8_t len[2];
        put_be(len, b.size(), 2);
        p.insert(p.end(), len, len + 2);
        p.insert(p.end(), b.begin(), b.end());
    }
    return p;
}

struct Sink {
    uint64_t next = 1;
    void operator()(const uint8_t* m, size_t n) {
        const Bytes want = body(next);
        assert(n == want.size() && (n == 0 || std::memcmp(m, want.data(), n) == 0));
        ++next;
    }
};
static size_t push(Receiver& r, Sink& s, const Bytes& exact, uint64_t now) {
    std::unique_ptr<uint8_t[]> p(new uint8_t[exact.size()]);  // ASan guards the end
    if (!exact.empty()) std::memcpy(p.get(), exact.data(), exact.size());
    return r.on_packet(p.get(), exact.size(), now, s);
}

static void test_directed() {
    Receiver r({1, 100, 1000, 50, 64});
    Sink s;
    assert(push(r, s, packet(1, 3), 0) == 3 && !r.gap());
    assert(push(r, s, packet(1, 3), 1) == 0 && r.stats().duplicate_packets == 1);  // line B copy
    assert(push(r, s, packet(6, 2), 10) == 0 && r.gap());                          // 4,5 missing
    assert(!r.poll(50));                                                           // line B may have it
    auto q = r.poll(110);
    assert(q && q->seq == 4 && q->count == 2);
    assert(!r.poll(500));                                                          // don't spam
    q = r.poll(1200);
    assert(q && q->seq == 4);                                                      // lost reply: retry
    assert(push(r, s, packet(3, 3), 1300) == 4 && !r.gap() && s.next == 8);        // overlap + held
    assert(push(r, s, packet(10, 0), 1400) == 0 && r.gap());                       // heartbeat exposes loss
    q = r.poll(1600);
    assert(q && q->seq == 8 && q->count == 2);
    push(r, s, packet(8, 2), 1700);
    assert(!r.finished());
    push(r, s, packet(10, kEndOfSession), 1800);
    assert(r.finished() && s.next == 10);

    assert(push(r, s, packet(10, 1, "OTHERSESSN"), 1900) == 0 && r.stats().wrong_session == 1);
    Bytes cut = packet(10, 3);
    for (size_t n = 0; n < cut.size(); ++n) assert(push(r, s, Bytes(cut.begin(), cut.begin() + long(n)), 2000) == 0);
    assert(r.stats().malformed == cut.size() && s.next == 10);
    std::puts("mold directed ...... ok");
}

static void test_stale() {
    Receiver::Config c;
    c.stale_gap_ns = 100;
    c.stale_quiet_ns = 5000;
    Receiver r(c);
    Sink s;
    assert(!r.stale(1'000'000));                       // nothing heard yet: not started
    push(r, s, packet(1, 2), 1000);
    push(r, s, packet(5, 1), 1010);
    assert(!r.stale(1100) && r.stale(1110));           // a brief hole is normal, a lasting one isn't
    push(r, s, packet(3, 2), 1200);
    assert(!r.stale(1200) && !r.stale(6199) && r.stale(6200));  // then silence
    push(r, s, packet(6, 0), 6300);                    // a heartbeat is enough
    assert(!r.stale(6300));
    std::puts("mold stale ......... ok");
}

static void test_random() {
    uint64_t requests = 0, gaps = 0;
    for (uint64_t seed = 1; seed <= 40; ++seed) {
        std::mt19937_64 rng(seed);
        auto chance = [&](int pct) { return int(rng() % 100) < pct; };
        Receiver r({1, 50, 400, 40, 32});  // small hold buffer: overflow must recover too
        Sink s;
        const uint64_t total = 5000;
        std::deque<std::pair<uint64_t, Bytes>> net;  // (arrival, packet), unsorted
        uint64_t now = 0, sent = 1;
        while (!r.finished()) {
            now += 10;
            assert(now < 100'000'000);
            for (int line = 0; line < 2; ++line) {
                static uint64_t seq0;
                static uint16_t cnt;
                if (line == 0) {
                    seq0 = sent;
                    cnt = uint16_t(std::min<uint64_t>(1 + rng() % 9, total + 1 - sent));
                    sent += cnt;
                }
                const Bytes p = cnt ? packet(seq0, cnt) : packet(total + 1, kEndOfSession);
                if (!chance(30)) net.emplace_back(now + rng() % 120, p);  // lost 30%, jittered
                if (chance(5)) net.emplace_back(now + rng() % 300, p);    // duplicated
            }
            for (size_t i = 0; i < net.size();)
                if (net[i].first <= now) { push(r, s, net[i].second, now); net.erase(net.begin() + long(i)); }
                else ++i;
            if (auto q = r.poll(now); q && !chance(30)) {                 // requests get lost too
                const uint16_t fits = std::min<uint16_t>(q->count, 12);   // server returns what fits
                if (!chance(30)) net.emplace_back(now + rng() % 200, packet(q->seq, fits));
            }
        }
        assert(s.next == total + 1 && r.stats().delivered == total);
        requests += r.stats().requests;
        gaps += r.stats().gaps;
    }
    std::printf("mold random ........ ok (40 sessions x 5000 messages, 30%% loss per line, "
                "%llu gaps, %llu requests)\n", (unsigned long long)gaps, (unsigned long long)requests);
}

int main() {
    test_directed();
    test_stale();
    test_random();
    std::puts("ALL MOLD TESTS PASSED");
    return 0;
}
