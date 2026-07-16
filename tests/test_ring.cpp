// Unit + stress tests for the SPSC ring. Every test runs against BOTH
// implementations (seq_cst reference and acquire/release optimized) -- any
// behavioural divergence between them would be a memory-ordering bug.
//
// Built two ways by the Makefile:
//   make test   ASan + UBSan (lifetime / UB coverage)
//   make tsan   ThreadSanitizer -- the two-thread stress test under a race
//               detector is the evidence that the relaxed/acquire/release
//               annotations in SpscRing are actually correct on weakly-ordered
//               ARM, not just "worked on my machine".
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "ring.hpp"

template <class Ring>
static void test_basics(const char* label) {
    {
        Ring r;  // empty ring rejects pops
        assert(r.was_empty());
        int v = -1;
        assert(!r.try_pop(v) && v == -1);
    }
    {
        Ring r;  // push then pop round-trips the value
        assert(r.try_push(42));
        assert(!r.was_empty());
        int v = 0;
        assert(r.try_pop(v) && v == 42);
        assert(r.was_empty());
    }
    {
        // capacity N holds N-1 entries (head == tail reserved for "empty")
        Ring r;
        for (int i = 0; i < 7; ++i) assert(r.try_push(i));
        assert(r.was_full());
        assert(!r.try_push(999));
        int v = 0;
        assert(r.try_pop(v) && v == 0);
        assert(!r.was_full());
        assert(r.try_push(7));
        for (int i = 1; i <= 7; ++i) { assert(r.try_pop(v)); assert(v == i); }
        assert(r.was_empty());
    }
    std::printf("ring basics %-8s ok\n", label);
}

template <class Ring>
static void test_wrap(const char* label) {
    Ring r;  // capacity 4: wrap the indices many times over
    for (int round = 0; round < 1000; ++round) {
        assert(r.try_push(round));
        int v = 0;
        assert(r.try_pop(v) && v == round);
    }
    assert(r.was_empty());
    std::printf("ring wrap   %-8s ok\n", label);
}

template <class Ring>
static void test_nontrivial(const char* label) {
    Ring r;  // non-trivial T: moves and slot reuse must not corrupt state
    assert(r.try_push(std::vector<int>{1, 2, 3}));
    assert(r.try_push(std::vector<int>{4, 5}));
    std::vector<int> out;
    assert(r.try_pop(out) && (out == std::vector<int>{1, 2, 3}));
    assert(r.try_pop(out) && (out == std::vector<int>{4, 5}));
    assert(r.was_empty());
    std::printf("ring moves  %-8s ok\n", label);
}

// Two-thread stress: producer pushes 0..N-1, consumer pops and sums.
// Sum N*(N-1)/2 catches lost/torn values; the monotonic check catches
// reordering. This is the test that runs under TSan.
template <class Ring>
static void test_stress(const char* label) {
    constexpr uint64_t kN = 200000;
    Ring ring;
    uint64_t sum = 0, count = 0, last = 0;
    bool monotonic = true;

    std::thread consumer([&] {
        while (count < kN) {
            uint64_t v = 0;
            if (ring.try_pop(v)) {
                if (count > 0 && v != last + 1) monotonic = false;
                last = v;
                sum += v;
                ++count;
            }
        }
    });
    for (uint64_t i = 0; i < kN; ++i)
        while (!ring.try_push(i)) {}  // spin: max contention on purpose
    consumer.join();

    assert(count == kN);
    assert(sum == kN * (kN - 1) / 2);
    assert(monotonic);
    assert(ring.was_empty());
    std::printf("ring stress %-8s ok (%llu msgs, in order)\n", label,
                (unsigned long long)kN);
}

int main() {
    test_basics<lob::SpscRing<int, 8>>("opt");
    test_basics<lob::SpscRingSeqCst<int, 8>>("seqcst");
    test_wrap<lob::SpscRing<int, 4>>("opt");
    test_wrap<lob::SpscRingSeqCst<int, 4>>("seqcst");
    test_nontrivial<lob::SpscRing<std::vector<int>, 4>>("opt");
    test_nontrivial<lob::SpscRingSeqCst<std::vector<int>, 4>>("seqcst");
    test_stress<lob::SpscRing<uint64_t, 1024>>("opt");
    test_stress<lob::SpscRingSeqCst<uint64_t, 1024>>("seqcst");
    std::puts("ALL RING TESTS PASSED");
    return 0;
}
