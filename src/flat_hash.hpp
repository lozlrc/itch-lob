// FlatMap: open-addressing hash map (u64 key -> POD value), linear probing,
// backward-shift deletion. Built instead of std::unordered_map because the
// order table is the hottest structure in the feed handler: one lookup per
// Execute/Cancel/Delete/Replace. Flat storage means one cache line per probe
// (vs a pointer chase per node), no per-insert allocation, and erase leaves
// no tombstones so probe chains never rot over a 350M-message day.
//
// Key 0 is reserved as the empty sentinel (ITCH order references are > 0).
#pragma once

#include <cstdint>
#include <vector>

template <class V>
class FlatMap {
  public:
    explicit FlatMap(size_t initial_pow2 = 20) { rehash(size_t(1) << initial_pow2); }

    // splitmix64 finalizer: cheap, and good enough to decorrelate sequential
    // order references (which arrive nearly monotonic) from probe positions.
    static inline uint64_t mix(uint64_t x) {
        x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27; x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return x;
    }

    V* find(uint64_t key) {
        size_t i = mix(key) & mask_;
        while (true) {
            if (keys_[i] == key) return &vals_[i];
            if (keys_[i] == 0) return nullptr;
            i = (i + 1) & mask_;
        }
    }

    // Insert or overwrite.
    V* insert(uint64_t key, const V& v) {
        if ((size_ + 1) * 10 >= cap_ * 7) rehash(cap_ * 2);  // grow at 0.7 load
        size_t i = mix(key) & mask_;
        while (keys_[i] != 0 && keys_[i] != key) i = (i + 1) & mask_;
        if (keys_[i] == 0) { keys_[i] = key; ++size_; }
        vals_[i] = v;
        return &vals_[i];
    }

    // Backward-shift deletion: walk forward from the hole; any entry whose
    // ideal slot is NOT cyclically inside (hole, entry] may be pulled back to
    // fill it. Compacts the chain, so lookups stay gap-free with no tombstones.
    bool erase(uint64_t key) {
        size_t i = mix(key) & mask_;
        while (true) {
            if (keys_[i] == 0) return false;
            if (keys_[i] == key) break;
            i = (i + 1) & mask_;
        }
        size_t j = i;
        while (true) {
            j = (j + 1) & mask_;
            if (keys_[j] == 0) break;
            size_t k = mix(keys_[j]) & mask_;  // entry j's ideal slot
            // Entry must stay if k lies cyclically in (i, j].
            bool stuck = (i <= j) ? (i < k && k <= j) : (i < k || k <= j);
            if (!stuck) {
                keys_[i] = keys_[j];
                vals_[i] = vals_[j];
                i = j;  // hole moves forward
            }
        }
        keys_[i] = 0;
        --size_;
        return true;
    }

    size_t size() const { return size_; }
    size_t capacity() const { return cap_; }

  private:
    void rehash(size_t ncap) {
        std::vector<uint64_t> ok = std::move(keys_);
        std::vector<V> ov = std::move(vals_);
        cap_ = ncap;
        mask_ = cap_ - 1;
        keys_.assign(cap_, 0);
        vals_.assign(cap_, V{});
        size_ = 0;
        for (size_t i = 0; i < ok.size(); ++i)
            if (ok[i] != 0) {
                size_t j = mix(ok[i]) & mask_;
                while (keys_[j] != 0) j = (j + 1) & mask_;
                keys_[j] = ok[i];
                vals_[j] = ov[i];
                ++size_;
            }
    }

    std::vector<uint64_t> keys_;
    std::vector<V> vals_;
    size_t cap_ = 0, mask_ = 0, size_ = 0;
};
