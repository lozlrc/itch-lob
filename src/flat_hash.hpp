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

    // splitmix64 finalizer: cheap, and good enough to spread order references,
    // which cluster in long runs, across the table.
    static inline uint64_t mix(uint64_t x) {
        x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27; x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return x;
    }

    const V* find(uint64_t key) const { return const_cast<FlatMap*>(this)->find(key); }
    V* find(uint64_t key) {
        size_t i = mix(key) & mask_;
        while (true) {
            // Empty first: with the key test first, find(0) would "match" the
            // first empty slot and hand back a stale value.
            if (keys_[i] == 0) return nullptr;
            if (keys_[i] == key) return &vals_[i];
            i = (i + 1) & mask_;
        }
    }

    // Insert or overwrite. By value: a reference could point into this table
    // and dangle if the insert grows it.
    V* insert(uint64_t key, V v) {
        reserve_one();
        size_t i = mix(key) & mask_;
        while (keys_[i] != 0 && keys_[i] != key) i = (i + 1) & mask_;
        if (keys_[i] == 0) { keys_[i] = key; ++size_; }
        vals_[i] = v;
        return &vals_[i];
    }

    // Claim a slot for a NEW key; nullptr if the key is already present. The
    // caller fills the value in. Same single probe as insert().
    V* insert_new(uint64_t key) {
        reserve_one();
        size_t i = mix(key) & mask_;
        while (keys_[i] != 0) {
            if (keys_[i] == key) return nullptr;
            i = (i + 1) & mask_;
        }
        keys_[i] = key;
        ++size_;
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

    // Start pulling a key's slot into cache ahead of the find/insert/erase.
    void prefetch(uint64_t key) const {
        const size_t i = mix(key) & mask_;
        __builtin_prefetch(&keys_[i], 1);
        __builtin_prefetch(&vals_[i], 1);
    }

    size_t size() const { return size_; }
    size_t capacity() const { return cap_; }
    // Times the table outgrew its initial size. Each one copies the whole
    // table on whatever message triggered it, so on the hot path this is a
    // multi-millisecond stall: size the table up front and expect 0 here.
    uint64_t growths() const { return growths_; }

  private:
    void reserve_one() {
        if ((size_ + 1) * 10 >= cap_ * 7) [[unlikely]] {  // grow at 0.7 load
            rehash(cap_ * 2);
            ++growths_;
        }
    }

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
    uint64_t growths_ = 0;
};
