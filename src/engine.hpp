// Feed engine: mmap the capture, walk the [u16 len | msg] framing, dispatch
// into the book. Latency is measured by SAMPLING (default: every 64th message
// is timed individually); throughput is measured over the whole run. Sampling
// keeps the timer out of 63/64 of the hot path so the throughput number stays
// honest -- the README documents the ~2x clock_gettime overhead baked into
// each individual sample.
#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

#include "book.hpp"
#include "itch.hpp"

namespace lob {

inline uint64_t now_ns() {
#ifdef __APPLE__
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
#endif
}

class Feed {
  public:
    Feed() : loc2sym_(1 << 16) {}

    inline void handle(const uint8_t* m) {
        using namespace itch;
        const uint8_t t = m[0];
        ++cnt[t];
        switch (t) {
            case AddOrder:
            case AddOrderMPID:
                mkt.add(be64(m + off::a_ref), be16(m + off::locate),
                        m[off::a_side] == 'B' ? 0 : 1, be32(m + off::a_shares),
                        be32(m + off::a_price));
                break;
            case Executed:
            case ExecutedPx:  // prints at another price; BOOK impact is identical
            case Cancel:
                mkt.reduce(be64(m + off::e_ref), be32(m + off::e_shares));
                break;
            case Delete:
                mkt.remove(be64(m + off::d_ref));
                break;
            case Replace:
                mkt.replace(be64(m + off::u_orig), be64(m + off::u_new),
                            be32(m + off::u_shares), be32(m + off::u_price));
                break;
            case StockDir: {
                uint16_t loc = be16(m + off::locate);
                std::string sym(reinterpret_cast<const char*>(m + off::r_stock), 8);
                sym.erase(sym.find_last_not_of(' ') + 1);
                loc2sym_[loc] = sym;
                sym2loc_[sym] = loc;
                break;
            }
            default:
                break;  // counted, not book-relevant
        }
    }

    int locate_of(const std::string& sym) const {
        auto it = sym2loc_.find(sym);
        return it == sym2loc_.end() ? -1 : int(it->second);
    }
    const std::string& sym_of(uint16_t loc) const { return loc2sym_[loc]; }

    Market mkt;
    uint64_t cnt[256] = {};

  private:
    std::vector<std::string> loc2sym_;
    std::unordered_map<std::string, uint16_t> sym2loc_;
};

struct RunResult {
    uint64_t msgs = 0;
    uint64_t bytes = 0;
    double wall_s = 0.0;
    bool truncated = false;
    std::vector<uint32_t> lat_ns;  // sampled per-message dispatch times

    double mmps() const { return msgs / wall_s / 1e6; }
    double gbps() const { return bytes / wall_s / 1e9; }
    uint32_t pct(double q) const {
        if (lat_ns.empty()) return 0;
        size_t i = size_t(q * double(lat_ns.size() - 1));
        return lat_ns[i];
    }
};

// sample_every must be a power of two (0 disables sampling).
inline RunResult run_file(const std::string& path, Feed& feed, uint64_t limit,
                          uint64_t sample_every) {
    RunResult r;
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) { std::perror("open"); return r; }
    struct stat st{};
    ::fstat(fd, &st);
    const size_t size = size_t(st.st_size);
    void* base = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (base == MAP_FAILED) { std::perror("mmap"); return r; }
    ::madvise(base, size, MADV_SEQUENTIAL);
    ::madvise(base, size, MADV_WILLNEED);

    const uint8_t* p = static_cast<const uint8_t*>(base);
    const uint8_t* end = p + size;
    const uint64_t mask = sample_every ? sample_every - 1 : ~0ull;
    if (sample_every) r.lat_ns.reserve(limit == ~0ull ? (1u << 23) : limit / sample_every + 1);

    const uint64_t t_start = now_ns();
    while (p + 2 <= end && r.msgs < limit) {
        const uint16_t len = itch::be16(p);
        p += 2;
        if (p + len > end) { r.truncated = true; break; }
        if (sample_every && (r.msgs & mask) == 0) {
            const uint64_t t0 = now_ns();
            feed.handle(p);
            r.lat_ns.push_back(uint32_t(now_ns() - t0));
        } else {
            feed.handle(p);
        }
        p += len;
        ++r.msgs;
    }
    r.wall_s = double(now_ns() - t_start) / 1e9;
    r.bytes = uint64_t(p - static_cast<const uint8_t*>(base));
    ::munmap(base, size);
    std::sort(r.lat_ns.begin(), r.lat_ns.end());
    return r;
}

}  // namespace lob
