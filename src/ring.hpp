// Single-producer / single-consumer lock-free ring buffer (fixed capacity).
//
// Two implementations, same interface:
//
//   SpscRingSeqCst<T, N>  every atomic op is seq_cst. Correct, simple, the
//                         reference to diff against.
//   SpscRing<T, N>        release/acquire/relaxed ordering, producer and
//                         consumer indices on separate cache lines. The one
//                         to actually use.
//
// The optimized version is measurably faster on Apple Silicon: ARM lowers a
// seq_cst store to a full DMB barrier, while a release store is a single STLR.
// x86 gets acquire/release for free on aligned loads/stores (only seq_cst
// stores pay an MFENCE), so the gap is architecture-dependent -- one of the
// most instructive differences between the two memory models, and the reason
// the seq_cst variant is kept around to benchmark against (see bench_ring).
//
// ARM is weakly ordered: a wrongly-relaxed memory_order that x86 would forgive
// actually breaks here. Every non-default ordering below carries its
// justification inline, and the two-thread stress test runs under TSan
// (make tsan) to back the reasoning with a race detector.
//
// Capacity must be a power of two (index masking instead of modulo). A ring
// of capacity N holds N-1 entries: head == tail is the "empty" sentinel.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

namespace lob {

// Stride used to keep producer- and consumer-owned state off each other's
// cache line. Apple M-series P-cores have 128-byte L1 lines (E-cores 64);
// the destructive-interference stride must be the max across cores, and
// over-padding on a 64-byte machine costs 64 harmless bytes, while
// under-padding on Apple Silicon silently serializes the two threads.
#ifdef __cpp_lib_hardware_interference_size
inline constexpr size_t kCacheLine = std::hardware_destructive_interference_size;
#else
inline constexpr size_t kCacheLine = 128;
#endif

// ---- reference implementation: everything seq_cst -------------------------
template <class T, size_t N>
class SpscRingSeqCst {
    static_assert(N > 0 && (N & (N - 1)) == 0, "capacity must be a power of two");
    static_assert(std::is_default_constructible_v<T>);

  public:
    SpscRingSeqCst() = default;
    SpscRingSeqCst(const SpscRingSeqCst&) = delete;             // copying a queue
    SpscRingSeqCst& operator=(const SpscRingSeqCst&) = delete;  // across threads is a bug

    static constexpr size_t capacity() { return N; }

    template <class U>
    [[nodiscard]] bool try_push(U&& v) {
        const size_t head = head_.load();
        const size_t next = (head + 1) & kMask;
        if (next == tail_.load()) return false;  // full
        slots_[head] = std::forward<U>(v);
        head_.store(next);
        return true;
    }

    [[nodiscard]] bool try_pop(T& out) {
        const size_t tail = tail_.load();
        if (tail == head_.load()) return false;  // empty
        out = std::move(slots_[tail]);
        tail_.store((tail + 1) & kMask);
        return true;
    }

    // Advisory snapshots: the other thread may move an index between the loads.
    [[nodiscard]] bool was_empty() const { return head_.load() == tail_.load(); }
    [[nodiscard]] bool was_full() const { return ((head_.load() + 1) & kMask) == tail_.load(); }

  private:
    static constexpr size_t kMask = N - 1;
    std::array<T, N> slots_{};
    std::atomic<size_t> head_{0};
    std::atomic<size_t> tail_{0};
};

// ---- optimized: acquire/release + cache-line-padded indices ----------------
//
// Without the padding, the producer's head_ store and the consumer's tail_
// store would fight over one cache line: every push/pop pair costs the other
// core an invalidation (hundreds of cycles). With it, each thread's index
// stays hot in its own L1 line.
template <class T, size_t N>
class SpscRing {
    static_assert(N > 0 && (N & (N - 1)) == 0, "capacity must be a power of two");
    static_assert(std::is_default_constructible_v<T>);

  public:
    SpscRing() = default;
    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    static constexpr size_t capacity() { return N; }

    template <class U>
    [[nodiscard]] bool try_push(U&& v) {
        // head_ is written only by this (producer) thread: relaxed load, there
        // is no other writer to synchronize with.
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t next = (head + 1) & kMask;
        // tail_ is written by the consumer. Acquire pairs with its release
        // store so a freed slot is actually visible before we reuse it.
        if (next == tail_.load(std::memory_order_acquire)) return false;
        slots_[head] = std::forward<U>(v);
        // Release publishes the slot write above together with the new head:
        // data writes happen-before the index becomes visible to the consumer.
        head_.store(next, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool try_pop(T& out) {
        // tail_ is consumer-private: relaxed.
        const size_t tail = tail_.load(std::memory_order_relaxed);
        // Acquire pairs with the producer's release store of head_; once we
        // observe head_ past tail, the slot contents are visible too.
        if (tail == head_.load(std::memory_order_acquire)) return false;
        out = std::move(slots_[tail]);
        // Release so the producer's acquire sees the slot freed only after our
        // read of it is done.
        tail_.store((tail + 1) & kMask, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool was_empty() const {
        return head_.load(std::memory_order_acquire) == tail_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool was_full() const {
        const size_t next = (head_.load(std::memory_order_acquire) + 1) & kMask;
        return next == tail_.load(std::memory_order_acquire);
    }

  private:
    static constexpr size_t kMask = N - 1;

    // alignas puts each index at the start of its own line; the trailing pad
    // keeps anything declared after it (the slot array) off that line too.
    alignas(kCacheLine) std::atomic<size_t> head_{0};
    char pad0_[kCacheLine - sizeof(std::atomic<size_t>)]{};
    alignas(kCacheLine) std::atomic<size_t> tail_{0};
    char pad1_[kCacheLine - sizeof(std::atomic<size_t>)]{};
    alignas(kCacheLine) std::array<T, N> slots_{};
};

}  // namespace lob
