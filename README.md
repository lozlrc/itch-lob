# itch-lob — ITCH 5.0 feed handler, limit order book, tick-to-trade engine

A market-data-to-execution engine in C++20: mmap a raw NASDAQ
TotalView-ITCH 5.0 capture, parse every message zero-copy, maintain the full
limit order book for every listed symbol — then hang a strategy off the book,
gate it with pre-trade risk, and match it against a zero-impact simulated
venue, with the tick-to-trade latency of the whole chain measured on a real
282M-message trading day.

```
make -j8            # release: ./itchlob ./pipeline ./bench_ring ./genitch
make test           # unit tests under ASan + UBSan
make tsan           # SPSC ring stress test under ThreadSanitizer
scripts/fetch_sample.sh 07302019          # one real trading day (~3.4GB gz -> 8.1GB)

./itchlob  data/07302019.NASDAQ_ITCH50    # pure book replay
./pipeline data/07302019.NASDAQ_ITCH50    # full tick-to-trade replay
./pipeline data/07302019.NASDAQ_ITCH50 --threaded   # feed thread -> SPSC ring -> strategy thread
./bench_ring                              # ring microbench, both memory-ordering variants
./genitch build/synth.itch 60000000       # deterministic synthetic day
```

## Architecture

```
                         single-threaded path
  ┌──────────────────────────────────────────────────────────────────┐
  │ mmap'd capture ─► frame walk ─► parse ─► Market (book)           │
  │                                            │                     │
  │                              book-event hook (compile-time)      │
  │                                            ▼                     │
  │                                     ImbalanceNode                │
  │                                            ▼                     │
  │                                  ThresholdOrderGenerator         │
  │                                            ▼                     │
  │                     FillBook ◄── positions read by RiskGate      │
  │                        ▲                   ▼                     │
  │                        └─ Fill ◄── MatchingEngine (const Market&,│
  │                                    zero market impact)           │
  └──────────────────────────────────────────────────────────────────┘

                         threaded path (--threaded)
  ┌───────────────────────────┐      ┌──────────────────────────────┐
  │ producer: frame walk,     │ SPSC │ consumer: parse ─► book ─►   │
  │ copy msg into 64B slot,   │ ring │ hook ─► same chain as above  │
  │ stamp sampled msgs        │─────►│ (all strategy state is       │
  │                           │ 4096 │  single-threaded)            │
  └───────────────────────────┘      └──────────────────────────────┘
```

Every arrow inside the chain is a template parameter, not a virtual call —
see the design note below.

## Measured performance

Apple M2 Pro (macOS, Apple clang, `-O3`), single run unless noted,
page-cache-warm file. Real day = NASDAQ 07/30/2019, **282,229,684 messages**;
synthetic day = 60M lifecycle-consistent messages, 512 symbols, ~3M standing
orders (`genitch`, deterministic). Latency is **sampled 1/64** so the timer
stays out of 63/64 of the hot path; each sample includes ~2× `clock_gettime`
(~40ns), and the clock's quantum on this machine is ~41.7ns — that is why
medians land on 42/83/125.

### Pure book (`./itchlob`, no strategy attached)

| input | throughput | p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|
| synthetic 60M msgs | **16.56M msgs/s** | 42 ns | 333 ns | 2.9 µs |
| real day 282.2M msgs | **7.96M msgs/s** | 42 ns | 500 ns | 1.5 µs |

The real day drains to **exactly 0 live orders** with **0 anomalies**
(unknown refs / over-reductions / zombie levels), peak ~1.96M live orders —
same result on every replay, strategy attached or not.

Session honesty note: the pure-book number moved across this session's runs —
7.17M msgs/s (p50 83, p99 584) measured *before* the book-event hook existed,
7.24 right after, 7.96–8.13 in three later back-to-back runs of the final
binary. The hook compiles to nothing when unused (see below), and the spread
(±6%, plus a p50 that flips between one and two clock quanta) is machine
state, not code: same file, same message count, same zero anomalies. The
claim this table supports is "adding the hook cost nothing", not "the code
got 11% faster while no one was looking".

### Tick-to-trade ladder (`./pipeline`, real day, strategy on every symbol)

Each rung adds work to every applied book event. Threshold 0.60, 100 shares
per intent, risk caps 100/order and 1,000 net/symbol, aggressive pricing.

| rung | throughput | p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|
| parse + book only (`itchlob`) | 7.96M msgs/s | 42 ns | 500 ns | 1.5 µs |
| + imbalance signal every event (`--threshold 2.0`, never trades) | 6.42M msgs/s | 84 ns | 580 ns | 4.5 µs |
| + threshold + risk gate + match (full chain) | **6.74M msgs/s** | **84 ns** | **540 ns** | **1.8 µs** |
| fill-producing messages only (n=431K samples) | — | 125 ns | 628 ns | 2.2 µs |

Reading it: the signal evaluation (a `top()` query + FP divide per event) is
the expensive rung, ~19% of throughput. The whole exec layer — threshold
check, risk projection, match against the touch, fill accounting — is close
to free on top of it: the full chain actually measured *faster* than the
signal-only rung (6.74 vs 6.42), i.e. rungs 2 and 3 are within run-to-run
noise of each other, which is what you'd hope for a chain that is an array
lookup and a handful of compares once inlined. The full run generated
**71.6M intents**, rejected 44.0M of them at the position cap (the gate
doing its job at feed rate), and produced **27.6M simulated fills** leaving
8,456 symbols with open positions at close; the ITCH book still ends the day
byte-identical: 0 live orders, 0 anomalies, because the sim never touches it.

Synthetic day, same config: 10.92M msgs/s full chain (p50 42, p99 334,
p99.9 1336) — lighter per-message book work than the real day, so the
strategy layer's share looks bigger.

### Threaded mode (`--threaded`: feed thread → SPSC ring → strategy thread)

| input | throughput | compute p50/p99 | e2e p50/p99 |
|---|---:|---:|---:|
| real day | **7.11M msgs/s** (single-threaded: 6.74) | 83 / 502 ns | 528 / 840 µs |
| synthetic | 8.96M msgs/s (single-threaded: 10.92) | 42 / 294 ns | 379 / 766 µs |

Two honest findings, reported as measured:

- **Threading helps on the real day (+5%) and hurts on the synthetic
  (−18%).** The ring hop (copy + push + pop, with two cores trading cache
  lines) costs the same either way; it only pays for itself when the
  consumer's per-message work is heavy enough to hide the producer's framing
  work behind it. Real-day book updates are heavier than synthetic ones, so
  the real day clears that bar and the synthetic day does not. A queue is
  not free speed.
- **e2e (push→done) is queue-depth, not code path.** The strategy thread is
  the bottleneck, so the ring sits near-full and a message waits
  ~capacity × per-msg-time ≈ 4096 × 140ns ≈ 570µs — which is what the
  measured 528µs p50 is. That is the correct number for "how stale is the
  message the strategy is acting on when the feed runs hot", and it is why
  real systems shed load or scale consumers instead of buffering deeper.
  Compute latency (pop→done) matches the single-threaded chain, as it must.

Both modes produce **byte-identical strategy results** (same 71,550,629
intents, same 27,563,149 fills) — the ring moves the work without changing it.

### SPSC ring (`./bench_ring`, 10M msgs, capacity 1024)

| variant | throughput | push→pop p50 | p99 | max |
|---|---:|---:|---:|---:|
| `seq_cst` every op (reference) | 13.1M msg/s | 50.0 µs | 200 µs | 1.7 ms |
| acquire/release + cache-line padded | **19.7M msg/s** | **34.3 µs** | 242 µs | 0.7 ms |

Across repeated runs the optimized variant held 17.8–21.5M msg/s against the
reference's 13.1–16.3M (macOS scheduler noise; p50s were rock-stable at ~34µs
vs ~50µs). The gap is the memory model: ARM lowers a `seq_cst` store to a
full `DMB` barrier while a release store is a single `STLR`, and padding the
producer/consumer indices onto separate 128B cache lines stops the two cores
invalidating each other per operation. Both variants stay in the tree —
`ring.hpp` documents every ordering choice, and the same stress test runs
against both under TSan (`make tsan`) because on weakly-ordered ARM a wrong
`relaxed` actually breaks, unlike on x86. Latency here is queue-depth
dominated (near-full ring), not handoff cost; the comparison between
variants is the meaningful number.

**The profile-driven iteration** (kept in the history on purpose): the first
version of the book used a per-side `std::map` and did 5.1M msgs/s on the
real day. `sample` profiling showed level create/destroy dominating — the
real mix is 44% adds / 42% deletes, so tree-node malloc/free churn was the
top cost, something the synthetic day had hidden. Swapping the trees for
best-at-back sorted vectors: **5.1 → 7.1M msgs/s (+40%), p99 1292 → 625 ns**
— while p50 stayed put, which is the O(1)-hot-path claim confirmed by
measurement: only the level-lifecycle tail moved.

## Design — why the hot path is O(1), and where the virtual calls aren't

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
  **backward-shift deletion** — one cache line per probe, no per-insert
  allocation, no tombstone rot across a 350M-message day. Order refs arrive
  nearly monotonic, so keys pass through a splitmix64 finalizer.
- **Order entries are 16 bytes** — four per cache line. **Price levels live
  in a pool** with a free list; each order stores its level index, which is
  what makes executes/cancels O(1).
- **Per-side sorted vectors keep the best price at the back**: level
  lifecycle clusters near the top of book, so inserts/erases memmove only
  the short tail behind the best, and best-price queries are a `back()`
  load. Chosen over `std::map` by profile (see above).
- **The strategy/exec chain stays O(1) per event**: the hook hands the
  listener a locate; imbalance is one `top()` (two `back()` loads through
  the level pool) and a divide; the risk gate is a flat-array position
  lookup and three compares; the matcher is another `top()` and a `min`.
  No allocation anywhere past setup.

**Where the virtual calls aren't:** the places a typical framework puts
them. The conventional wiring for this pipeline is listener interfaces —
`BookEventListener`, `SignalListener`, `IntentListener`, `FillListener` —
one virtual call per edge per message. Here every stage is a **template
parameter of the stage above** (`Feed<ImbalanceNode<ThresholdOrderGenerator<
RiskGate<MatchingEngine<FillBook>>>>>`), so the whole tick-to-trade chain is
one statically-dispatched, fully-inlinable call tree: zero virtual calls
between mmap'd byte and simulated fill. Two costs are paid for that, openly:
the pipeline topology is fixed at compile time (a config-driven graph would
need the vtables back), and wiring cycles — the gate reads positions the
engine's fills produce — are broken by data flow (both sides reference the
`FillBook`) rather than by listener registration. The hook itself is a
policy template: `Feed<>` (the default `NullListener`) compiles every hook
site to nothing, which is why the pure-book table above did not move when
the hook landed.

- **Parsing** (src/itch.hpp): explicit byte offsets + `memcpy` +
  `__builtin_bswap` — the strict-aliasing-safe way to read unaligned
  big-endian wire data; compilers lower it to a single load + byte swap.
  No allocations, no exceptions in the hot path.

## Correctness

- **Unit tests under ASan + UBSan** (`make test`): the hash table under
  collision + erase churn, book semantics (partial/full executes, cancels,
  deletes, replaces, best-price fall-through), big-endian wire offsets via
  hand-built messages, framing with a truncated tail — plus the ported
  layer: imbalance edge cases (empty side, wrong symbol, all-symbols mode),
  threshold/deadband and both pricing modes, risk-gate approval/rejection
  including pessimistic projection, exact-cap fits and reduce-toward-flat,
  matching-engine fills (resting price, partial, non-crossable, empty book,
  **zero-impact invariant**: the ITCH book is bit-identical after a fill),
  the latency histogram's error bound, and the full chain driven through
  `Feed` with hand-built ITCH bytes.
- **SPSC ring under ThreadSanitizer** (`make tsan`): a two-thread stress
  test (200K messages, sum + monotonicity checks) runs against BOTH memory
  ordering variants; any divergence between `seq_cst` and acquire/release
  behaviour would be a memory-ordering bug. TSan reports zero races.
- **Threading changes nothing**: `--threaded` and single-threaded runs
  produce identical intent/order/fill counts on both the synthetic and the
  real day (this is checked by eyeball per run, not by a test — the counts
  are printed).
- **Dual-implementation cross-check**: `scripts/crosscheck.py` replays the
  same capture into a dict-based Python book and diffs top-K depth against
  `./itchlob --symbol X --limit N`; empty diff on a 10M-message synthetic
  run and on AAPL 20M messages into the real day.
- **Runtime invariants as counters, not asserts**: unknown refs,
  over-reductions, zombie levels — 0 across all 282M real messages, with
  and without the strategy attached.

## Honesty notes

- **Zero market impact is an assumption, not physics.** The recorded feed
  already contains what other participants did without us; consuming resting
  liquidity in the backtest would double-count it. So the sim engine never
  mutates the ITCH-driven book (enforced by `const Market&`), fills at the
  touch, and drops the unfilled remainder — no resting, no walking deeper
  levels. That tracks reality for sizes small relative to the touch and
  degrades as size grows; an impact model and multi-level walks are the
  first two upgrades if this were to price anything for real.
- **The strategy is a load generator, not alpha.** Top-of-book imbalance
  with a threshold fires on essentially every lopsided book in the market
  (71.6M intents/day); its purpose is to exercise signal→risk→match at full
  feed rate and to prove the risk gate holds under fire (44M rejects). The
  $13.6B of simulated notional it "traded" is exactly as meaningful as a
  load test's requests-per-second.
- **macOS tails are scheduler jitter.** No `isolcpus`, no pinning, no
  realtime scheduler; the p99.9s and maxes above include preemptions
  (multi-ms maxes on 40s runs). Engineering latency (p50/p99) reflects the
  code path; on isolated Linux cores the tail typically lands within ~2× of
  p50, and that delta is what the roadmap below is for.
- **Synthetic ≠ real.** The generator holds lifecycle invariants and a
  realistic standing-order load, but real feeds have burstier symbol
  locality and a different message mix — visible above as the 2×
  pure-book throughput gap and the opposite sign of the threading delta.
- **Single-threaded strategy by design.** The threaded mode moves *framing*
  off the strategy core; the book+strategy+exec state itself stays
  single-threaded and shardable by symbol, which is the production scaling
  story (and why the consumer, not the ring, is the bottleneck).
- Timer quantum on this machine is ~41.7ns and every sample carries ~2×
  `clock_gettime`; sampled medians are honest to within one quantum.
  Numbers are hardware-specific; the methodology and the deltas are the
  point, not laptop bragging rights.

## Roadmap (the latency ladder)

The engine is deliberately I/O-agnostic — `Feed::handle(msg)` doesn't care
where bytes come from, and the strategy hangs off a hook that doesn't care
who calls it. Next steps, in order, on a Linux box:

1. **UDP replay harness**: stream the capture as MoldUDP64 packets between
   two hosts (or netns), reassemble, feed the same book.
2. **The ladder**: identical handler behind three ingest paths —
   `epoll` → `io_uring` → **`AF_XDP`** (kernel bypass) — pinned cores,
   busy-polling, hugepages; publish wire-to-book and wire-to-trade p50/p99
   for each rung. The comparison table is the point: same code, same data,
   only the kernel's role changes.
3. **Deeper sim**: multi-level matching, queue-position modeling, and an
   impact model — the exec-side honesty upgrades called out above.
4. Gap handling / A-B feed arbitration, the production concerns that make
   feed handlers actually hard.

Kernel bypass is a *LAN/colo* tool: it pays when the network hop is
microseconds. For internet-RTT venues it is the wrong tool — the wire
dominates. Knowing which regime you are in is the skill.
