// Latency histogram: log-linear buckets, O(1) record, fixed 32KB footprint.
//
// Same idea as HdrHistogram (log2 octaves split into linear sub-buckets),
// hand-rolled instead of pulled in as a dependency: the pipeline needs exactly
// record() + percentile(), and 60 lines beat a FetchContent'd C library the
// rest of this Makefile-built repo would have to carry.
//
// Layout: values 0..63 are exact; above that, each power-of-two octave is
// split into 64 linear sub-buckets, so the relative bucket width is 1/64
// (~1.6%) everywhere -- percentile() returns the bucket midpoint, i.e. worst
// case ~0.8% off the true value, far below run-to-run scheduler noise.
// Range covers the full uint64; min/max are tracked exactly.
//
// Why not the sorted-vector approach engine.hpp uses for the pure-book path?
// A vector of every sample costs memory proportional to the run (282M-message
// day -> gigabytes if unsampled) and a big sort at the end; the histogram is
// constant-size no matter how many samples land in it. The pipeline records
// SAMPLED latencies into it (same 1/64 discipline as the book path), so both
// mechanisms stay out of the untimed messages' way.
#pragma once

#include <cstdint>

namespace lob {

class LatHist {
  public:
    inline void record(uint64_t v) {
        ++counts_[bucket(v)];
        ++n_;
        if (v < min_) min_ = v;
        if (v > max_) max_ = v;
    }

    // q in [0,1]; rank convention matches RunResult::pct (index q*(n-1) of the
    // conceptually-sorted samples). Returns the bucket midpoint; 0 if empty.
    uint64_t pct(double q) const {
        if (n_ == 0) return 0;
        uint64_t rank = uint64_t(q * double(n_ - 1));
        uint64_t cum = 0;
        for (uint32_t i = 0; i < kBuckets; ++i) {
            cum += counts_[i];
            if (cum > rank) return midpoint(i);
        }
        return max_;
    }

    uint64_t count() const { return n_; }
    uint64_t min() const { return n_ ? min_ : 0; }
    uint64_t max() const { return max_; }

  private:
    static constexpr uint32_t kSub = 64;  // sub-buckets per octave (1/64 width)
    static constexpr uint32_t kBuckets = 64 * kSub;

    static inline uint32_t bucket(uint64_t v) {
        if (v < kSub) return uint32_t(v);
        const int msb = 63 - __builtin_clzll(v);
        const uint32_t octave = uint32_t(msb - 5);      // 1 for msb 6
        const uint32_t sub = uint32_t(v >> (msb - 6)) & (kSub - 1);
        return octave * kSub + sub;
    }

    static inline uint64_t midpoint(uint32_t i) {
        if (i < kSub) return i;
        const uint32_t octave = i / kSub, sub = i % kSub;
        const int msb = int(octave) + 5;
        const uint64_t lo = uint64_t(kSub + sub) << (msb - 6);
        return lo + (uint64_t(1) << (msb - 6)) / 2;
    }

    uint64_t counts_[kBuckets] = {};
    uint64_t n_ = 0;
    uint64_t min_ = ~0ull;
    uint64_t max_ = 0;
};

}  // namespace lob
