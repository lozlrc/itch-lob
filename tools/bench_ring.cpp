// bench_ring -- SPSC ring microbenchmark, both memory-ordering variants.
//
//   ./bench_ring [n_msgs=1000000]
//
// Producer stamps each message with now_ns() and pushes; consumer pops and
// records (pop_time - push_time). Reports throughput and latency percentiles
// for the seq_cst reference and the acquire/release + cache-line-padded
// version -- the delta IS the point of keeping both implementations.
//
// Read the latency numbers for what they are: with the producer outrunning
// the consumer the ring sits near-full, so a pushed message waits roughly
// (ring depth x per-op time) before it is popped. That is queue-depth
// latency, realistic for a saturated feed, NOT single-hop handoff cost --
// a ping-pong RTT bench would land orders of magnitude lower. Throughput
// and the variant-to-variant delta are the meaningful comparison. macOS:
// no isolcpus, no pinning; tails include scheduler jitter.
#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "../src/engine.hpp"  // now_ns
#include "../src/ring.hpp"

namespace {

struct Stamp {
    uint64_t t_push = 0;
};

template <class Ring>
void run(const char* label, size_t n) {
    Ring ring;
    std::vector<uint64_t> lat;
    lat.reserve(n);

    const uint64_t t_start = lob::now_ns();
    std::thread consumer([&] {
        Stamp s;
        size_t got = 0;
        while (got < n) {
            if (ring.try_pop(s)) {
                lat.push_back(lob::now_ns() - s.t_push);
                ++got;
            }
        }
    });
    for (size_t i = 0; i < n; ++i) {
        Stamp s{lob::now_ns()};
        while (!ring.try_push(s)) {}  // spin: keep both threads hot
    }
    consumer.join();
    const double wall_s = double(lob::now_ns() - t_start) / 1e9;

    std::sort(lat.begin(), lat.end());
    auto pct = [&](double q) { return lat[size_t(q * double(lat.size() - 1))]; };
    std::printf("%-34s %8.2f M msg/s   p50 %" PRIu64 "  p99 %" PRIu64
                "  p99.9 %" PRIu64 "  max %" PRIu64 " ns\n",
                label, double(n) / wall_s / 1e6, pct(0.50), pct(0.99),
                pct(0.999), lat.back());
}

}  // namespace

int main(int argc, char** argv) {
    size_t n = 1'000'000;
    if (argc > 1) n = size_t(std::strtoull(argv[1], nullptr, 10));
    constexpr size_t kCap = 1024;
    std::printf("SPSC ring bench: %zu msgs, capacity %zu, push->pop latency\n"
                "(queue-depth dominated when near-full; see file header)\n\n",
                n, kCap);
    run<lob::SpscRingSeqCst<Stamp, kCap>>("seq_cst (reference)", n);
    run<lob::SpscRing<Stamp, kCap>>("acquire/release + padded", n);
    return 0;
}
