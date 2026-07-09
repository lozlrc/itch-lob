# itch-lob — NASDAQ ITCH 5.0 feed handler + limit order book

A single-threaded market-data engine in C++20: mmap a raw NASDAQ
TotalView-ITCH 5.0 capture, parse every message zero-copy, and maintain the
full limit order book for every listed symbol — measured, tested, and
cross-checked against an independent reference implementation.

```
make            # release build  ->  ./itchlob
make test       # unit tests under ASan + UBSan
scripts/fetch_sample.sh 07302019     # one real trading day (~3.4GB gz -> 8.1GB)
./itchlob data/07302019.NASDAQ_ITCH50
```

## Measured performance

Apple M-series laptop, single core, release build (`-O3`), page-cache-warm
file. Synthetic day: 60M lifecycle-consistent messages, 512 symbols, standing
book held at ~3M live orders (what a real mid-morning looks like to the order
table). Real-day numbers are from the full NASDAQ capture below.

| input | throughput | p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|
| synthetic 60M msgs, 3M standing orders | **16.4M msgs/s** | 42 ns | 333 ns | 1.5 µs |
| real day 07/30/2019, **282,229,684 msgs** | **7.1M msgs/s** | 83 ns | 625 ns | 4.9 µs |

The real day drains to **exactly 0 live orders** at session end with **0
anomalies** (unknown refs / over-reductions / zombie levels) -- the engine
tracked every order lifecycle of an entire NASDAQ day, peak ~1.96M live
orders.

**The profile-driven iteration** (kept in the history on purpose): the first
version used a per-side `std::map` for price ordering and did 5.1M msgs/s on
the real day. `sample` profiling showed level create/destroy dominating --
the real mix is 44% adds / 42% deletes, so tree-node malloc/free churn was
the top cost, something the synthetic day (fewer symbols, tighter books) had
hidden. Swapping the trees for best-at-back sorted vectors: **5.1 -> 7.1M
msgs/s (+40%), p99 1292 -> 625 ns** -- while p50 stayed at 83 ns, which is
the O(1)-hot-path claim confirmed by measurement: only the level-lifecycle
tail moved.

Latency is **sampled** (every 64th message timed individually) so the timer
stays out of 63/64 of the hot path; each sample includes ~2× `clock_gettime`
overhead (~40ns on this machine). Throughput is wall-clock over the whole
run. Numbers are hardware-specific; the point is the methodology and the
deltas, not laptop bragging rights.

## Design — why the hot path is O(1)

The load-bearing fact about ITCH: **Execute / Cancel / Delete / Replace carry
only an order reference** — no price, no side, no symbol. So the engine is
order-table-bound, not tree-bound:

```
E/C/X/D/U : flat-hash lookup of order_ref -> order remembers its LEVEL
            -> bump level qty in place ................................ O(1)
A/F       : flat-hash lookup of (locate,side,price) -> existing level .. O(1)
            (only a NEW level touches the sorted side vector)
level dies: erase from the sorted side vector (short memmove), rare
```

- **`FlatMap`** (src/flat_hash.hpp): open addressing, linear probing,
  **backward-shift deletion** — flat storage means one cache line per probe
  instead of a pointer chase per node, no per-insert allocation, and no
  tombstone rot across a 350M-message day. Order refs arrive nearly
  monotonic, so keys pass through a splitmix64 finalizer before probing.
- **Order entries are 16 bytes** (shares, price, level index, locate, side):
  four per cache line.
- **Price levels live in a pool** with a free list; each order stores its
  level index, which is what makes executes/cancels O(1).
- **The per-side sorted vectors keep the best price at the back** (bids
  ascending, asks descending): level lifecycle clusters near the top of book,
  so inserts/erases memmove only the short tail behind the best, and
  best-price queries are a `back()` load. Chosen over `std::map` by profile
  (see above) — contiguous memory beats pointer-chasing trees at this scale.
- **Parsing** (src/itch.hpp): explicit byte offsets + `memcpy` +
  `__builtin_bswap` — the strict-aliasing-safe way to read unaligned
  big-endian wire data; compilers lower it to a single load + byte swap.
  No allocations, no virtual dispatch, no exceptions in the hot path.

## Correctness

- **Unit tests under ASan + UBSan** (`make test`): the hash table under
  collision + erase churn (the backward-shift algorithm is exactly the kind
  of code that looks right and isn't), book semantics (partial/full executes,
  cancels, deletes, replaces across price levels, best-price fall-through),
  big-endian wire offsets via hand-built messages, and framing with a
  truncated tail.
- **Dual-implementation cross-check**: `scripts/crosscheck.py` replays the
  same capture into a dict-based Python book and prints the same top-K depth
  as `./itchlob --symbol X --limit N`; `diff` is empty both on a 10M-message
  synthetic run and on **AAPL 20M messages into the real day** — two
  independent implementations, identical books to the share.
- **Runtime invariants as counters, not asserts**: unknown order refs,
  over-reductions, zombie levels are counted and reported every run — 0 on
  the synthetic day AND 0 across all 282M real messages.

## Honesty notes

- Synthetic ≠ real: the generator holds book-lifecycle invariants and a
  realistic standing-order load, but real feeds have burstier symbol
  locality and a different message mix. Both numbers are reported.
- Single-threaded by design: the goal is per-core efficiency you can reason
  about; sharding by symbol is the production scaling story, not threads
  fighting over one book.
- mmap + page-cache-warm measurement isolates parse+book cost from disk I/O.
  Cold-cache runs are I/O-bound and say nothing about the engine.

## Roadmap (the latency ladder)

The engine is deliberately I/O-agnostic — `Feed::handle(msg)` doesn't care
where bytes come from. Next steps, in order, on a Linux box:

1. **UDP replay harness**: stream the capture as MoldUDP64 packets between
   two hosts (or netns), reassemble, feed the same book.
2. **The ladder**: identical handler behind three ingest paths —
   `epoll` → `io_uring` → **`AF_XDP`** (kernel bypass) — pinned cores,
   busy-polling, hugepages; publish wire-to-book p50/p99 for each rung.
   The comparison table is the point: same code, same data, only the
   kernel's role changes.
3. Gap handling / A-B feed arbitration, the production concerns that make
   feed handlers actually hard.

Kernel bypass is a *LAN/colo* tool: it pays when the network hop is
microseconds. For internet-RTT venues (crypto/web APIs) it is the wrong
tool — the wire dominates. Knowing which regime you are in is the skill.
