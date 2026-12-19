// Tick-to-trade pipeline: the full chain assembled, plus two replay drivers.
//
//   mmap ITCH file -> parse -> book -> hook -> imbalance -> threshold
//                                   -> risk gate -> sim match -> fills
//
// Single-threaded driver: same mmap/framing walk as engine.hpp's run_file,
// but "latency" now means the WHOLE chain for one message -- parse, book
// mutation, signal, risk decision, match, fill accounting -- recorded into
// log-linear histograms (hist.hpp), sampled 1/64 like the pure-book path so
// the untimed 63/64 of messages run free of clock_gettime.
//
// Threaded driver: the same discipline real shops use -- a feed-handler
// thread walks the capture and pushes raw messages into the SPSC ring; the
// strategy thread pops and runs book + strategy + exec. Two histograms:
//   compute   pop -> done   (the code path, comparable to single-threaded)
//   e2e       push -> done  (adds queue wait; when the producer outruns the
//                            consumer the ring stays near-full and this is
//                            dominated by ring depth x consumer rate, NOT by
//                            push/pop cost -- report it, don't hide it)
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

#include "engine.hpp"
#include "exec.hpp"
#include "hist.hpp"
#include "ring.hpp"
#include "signal.hpp"

namespace lob {

// The concrete chain: fills -> FillBook (positions/stats), engine matches
// against the feed's own market, gate reads positions back from the book.
struct Pipeline {
    struct Config {
        double threshold = 0.60;   // |imbalance| to act on
        uint32_t shares = 100;     // shares per intent
        uint32_t max_order = 100;  // risk: per-order share cap
        int64_t max_pos = 1000;    // risk: |net position| cap per symbol
        uint32_t target = ~0u;     // locate to follow; ~0u = all symbols
        bool mid_pricing = false;  // price at mid instead of crossing
    };

    using Engine = MatchingEngine<FillBook>;
    using Gate = RiskGate<Engine>;
    using Gen = ThresholdOrderGenerator<Gate>;
    using Node = ImbalanceNode<Gen>;

    FillBook fills;
    Engine engine;
    Gate gate;
    Gen gen;
    Node node;

    // The stages hold references to each other, so a copy would keep feeding
    // the ORIGINAL's engine and fill book.
    Pipeline(const Pipeline&) = delete;
    Pipeline& operator=(const Pipeline&) = delete;

    Pipeline(const Market& mkt, const Config& c)
        : engine(mkt, fills),
          gate({c.max_order, c.max_pos}, fills, engine),
          gen(c.threshold, c.shares, gate,
              c.mid_pricing ? Gen::Pricing::Mid : Gen::Pricing::Aggressive),
          node(c.target, gen) {}
};

using PipelineFeed = Feed<Pipeline::Node>;

struct PipeResult {
    uint64_t msgs = 0;
    uint64_t bytes = 0;
    double wall_s = 0.0;
    bool truncated = false;
    LatHist lat;       // sampled: full chain per message
    LatHist lat_fill;  // subset of samples that produced >= 1 fill
    LatHist lat_e2e;   // threaded only: push -> done (queue wait + compute)

    double mmps() const { return double(msgs) / wall_s / 1e6; }
    double gbps() const { return double(bytes) / wall_s / 1e9; }
};

namespace detail {

struct Mapped {
    const uint8_t* base = nullptr;
    size_t size = 0;
};

inline Mapped map_file(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) { std::perror("open"); return {}; }
    struct stat st{};
    ::fstat(fd, &st);
    const size_t size = size_t(st.st_size);
    void* base = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (base == MAP_FAILED) { std::perror("mmap"); return {}; }
    ::madvise(base, size, MADV_SEQUENTIAL);
    ::madvise(base, size, MADV_WILLNEED);
    return {static_cast<const uint8_t*>(base), size};
}

}  // namespace detail

// ---- single-threaded tick-to-trade replay -----------------------------------
// sample_every must be a power of two (0 disables latency sampling).
inline PipeResult run_pipeline_file(const std::string& path, PipelineFeed& feed,
                                    const FillBook& fills, uint64_t limit,
                                    uint64_t sample_every,
                                    unsigned lookahead = kDefaultLookahead) {
    PipeResult r;
    auto m = detail::map_file(path);
    if (!m.base) return r;
    const uint8_t* p = m.base;
    const uint8_t* end = p + m.size;
    const uint64_t mask = sample_every ? sample_every - 1 : ~0ull;

    const uint64_t t_start = now_ns();
    Lookahead<PipelineFeed> ahead(feed, p, end, lookahead);
    while (end - p >= 2 && r.msgs < limit) {
        ahead.step();
        const uint16_t len = itch::be16(p);
        if (end - p - 2 < len) { r.truncated = true; break; }
        p += 2;
        if (sample_every && (r.msgs & mask) == 0) {
            const uint64_t fills_before = fills.stat_fills;
            const uint64_t t0 = now_ns();
            feed.handle(p, len);
            const uint64_t dt = now_ns() - t0;
            r.lat.record(dt);
            if (fills.stat_fills > fills_before) r.lat_fill.record(dt);
        } else {
            feed.handle(p, len);
        }
        p += len;
        ++r.msgs;
    }
    if (r.msgs < limit && p != end) r.truncated = true;
    r.wall_s = double(now_ns() - t_start) / 1e9;
    r.bytes = uint64_t(p - m.base);
    ::munmap(const_cast<uint8_t*>(m.base), m.size);
    return r;
}

// ---- threaded tick-to-trade replay -------------------------------------------
// Producer copies each framed message into a fixed slot and pushes; consumer
// pops and runs the identical chain. Slots are 64B payload (ITCH 5.0 messages
// cap at 50B) + length + a push timestamp that is only stamped on sampled
// messages so the producer's clock calls stay off the common path too.
struct MsgSlot {
    uint8_t bytes[64];
    uint16_t len = 0;
    uint64_t t_push = 0;  // 0 = not a sampled message
};

template <size_t RingCap = 4096>
inline PipeResult run_pipeline_file_threaded(const std::string& path,
                                             PipelineFeed& feed,
                                             const FillBook& fills,
                                             uint64_t limit,
                                             uint64_t sample_every) {
    PipeResult r;
    auto m = detail::map_file(path);
    if (!m.base) return r;

    // Heap-allocate: the ring is RingCap x 80B and stack frames are not the
    // place for it. unique_ptr keeps the error paths leak-free.
    auto ring = std::make_unique<SpscRing<MsgSlot, RingCap>>();
    std::atomic<bool> done{false};
    const uint64_t mask = sample_every ? sample_every - 1 : ~0ull;

    const uint64_t t_start = now_ns();
    std::thread consumer([&] {
        MsgSlot s;
        while (true) {
            if (ring->try_pop(s)) {
                if (s.t_push) {
                    const uint64_t fills_before = fills.stat_fills;
                    const uint64_t t0 = now_ns();
                    feed.handle(s.bytes, s.len);
                    const uint64_t t1 = now_ns();
                    r.lat.record(t1 - t0);
                    r.lat_e2e.record(t1 - s.t_push);
                    if (fills.stat_fills > fills_before)
                        r.lat_fill.record(t1 - t0);
                } else {
                    feed.handle(s.bytes, s.len);
                }
            } else if (done.load(std::memory_order_acquire)) {
                if (ring->was_empty()) break;
            }
        }
    });

    const uint8_t* p = m.base;
    const uint8_t* end = p + m.size;
    MsgSlot s;
    while (end - p >= 2 && r.msgs < limit) {
        const uint16_t len = itch::be16(p);
        if (end - p - 2 < len) { r.truncated = true; break; }
        p += 2;
        // No ITCH 5.0 message is longer than 50 bytes. An oversized one is
        // counted by type like the single-threaded path does; the tail that
        // doesn't fit the slot holds no field the engine reads.
        s.len = len < sizeof(s.bytes) ? len : uint16_t(sizeof(s.bytes));
        std::memcpy(s.bytes, p, s.len);
        s.t_push = (sample_every && (r.msgs & mask) == 0) ? now_ns() : 0;
        while (!ring->try_push(s)) {}  // spin; consumer is the bottleneck
        p += len;
        ++r.msgs;
    }
    if (r.msgs < limit && p != end) r.truncated = true;
    done.store(true, std::memory_order_release);
    consumer.join();
    r.wall_s = double(now_ns() - t_start) / 1e9;
    r.bytes = uint64_t(p - m.base);
    ::munmap(const_cast<uint8_t*>(m.base), m.size);
    return r;
}

}  // namespace lob
