# itch-lob: market data to orders, end to end

[![ci](https://github.com/lozlrc/itch-lob/actions/workflows/ci.yml/badge.svg)](https://github.com/lozlrc/itch-lob/actions/workflows/ci.yml)

A trading system in C++20, small enough to read in an afternoon: a NASDAQ
TotalView-ITCH 5.0 feed handler and full-depth order book, a UDP feed that
recovers lost packets, a strategy, pre-trade risk and an order manager that
speaks OUCH, and an exchange simulator that knows where our order stands in the
queue. Everything is measured on a real trading day of 282,229,684 messages.

```
  exchange ---- line A ----+
     |    ---- line B ----+--> sequencer ---> feed handler ---> order book
     |<--- re-request ----+    (mold.hpp)     (engine.hpp)      (book.hpp)
     |                                                              |
     |                                                              v
     |    OUCH bytes      order manager, limits, kill switch     strategy
     +<-----------------> (oms.hpp, ouch.hpp, gateway.hpp) <--- (maker.hpp)
   simulated (sim.hpp): queue position, latency, fees
```

```
make -j8                                  # everything
make test                                 # unit + randomized tests, ASan + UBSan
make tsan                                 # queue stress under ThreadSanitizer
scripts/smoke.sh                          # end-to-end checks on a synthetic day
scripts/fetch_sample.sh 07302019          # one real day (~3.4 GB gz -> 8.1 GB)

./itchlob    data/07302019.NASDAQ_ITCH50  # book replay
./backtest   data/07302019.NASDAQ_ITCH50  # one strategy, four levels of realism
./udp_replay data/07302019.NASDAQ_ITCH50 --loss 5 --reorder 5
./pipeline   data/07302019.NASDAQ_ITCH50  # compute-only latency of the hot chain
```

## Results

These measurements used the earlier memory-mapped replay with a separate
price-level hash table. Apple M2 Pro laptop, Apple clang 17, `-O3`, no core
pinning, file in the page cache. Real day: NASDAQ, 07/30/2019.

### The book

Full day, four interleaved runs of each build:

| build | throughput | p50 | p99 | p99.9 | worst sampled |
|---|---:|---:|---:|---:|---:|
| before | 7.2 to 8.0 M msgs/s | 83 ns | 500 to 542 ns | 1.3 to 2.0 µs | 3 to 35 ms |
| **with prefetch** | **8.6 to 9.5 M msgs/s** | **42 ns** | **375 ns** | **0.54 to 0.63 µs** | **15 to 82 µs** |

The day ends with 0 live orders and 0 anomalies, from a peak of 1.96M live
orders. Three changes got it here, each found by measuring:

1. **Sorted vectors instead of trees** (+40%, p99 1292 to 625 ns). The first
   version kept price levels in `std::map`. Profiling a real day showed the cost
   was creating and destroying levels: 44% of messages are adds and 42% are
   deletes. Levels come and go near the best price, so a vector with the best
   price at the back only moves a short tail.
2. **Prefetching a few messages ahead** (+14 to 20%). Nearly every message is one
   lookup in a table of millions of orders, so the book waits on memory. The
   handler starts loading the slots for the next 8 messages early. File
   lookahead stops at the end of each block. The UDP driver handles messages
   directly as the sequencer delivers them.
3. **No table growth during the day.** The old price-level table doubled in
   mid-session, which stopped everything for about 9 ms, once. Sizing it up
   front removed that pause. The current book has dropped that table entirely.

Latency is sampled on 1 message in 64 and includes about 2 clock reads. The
clock ticks every 41.7 ns, so "42 ns" means "one tick or less". The prefetch
itself runs outside the timed section; throughput includes it.

### How much does realism change a backtest?

The same market maker (joins the best bid and offer with 100 shares, limit 300)
on INTC, CSCO, MU, AAPL and MSFT, in one pass over the day:

| assumptions | fills | P&L | price move after a fill |
|---|---:|---:|---:|
| always first in line, instant, no fees | 25,721 | -$4,171 | -$0.0021 |
| + real queue position | 5,487 | -$621 | -$0.0016 |
| + 20 µs each way | 7,411 | -$1,321 | -$0.0030 |
| + fees and rebates | 7,411 | -$228 | -$0.0030 |

- **Queue position removes 4 out of 5 fills.** Most of the time the price moves
  before our turn comes.
- **Delay adds fills, and they're bad ones.** They're the orders we had already
  tried to cancel. The average loss in the second after a fill nearly doubles.
- The strategy loses money, as a strategy this simple should. It's here to give
  the simulator something to price. One day and five stocks say nothing about
  profitability, and the fee ($0.0030), rebate ($0.0020) and delay are
  assumptions set by flags, not a real fee schedule.

### Losing packets on purpose

`udp_replay` sends the capture over two UDP lines that each drop and reorder
packets at random, runs the book and the strategy off what arrives, sends every
order as OUCH bytes, then compares with a plain file replay:

```
messages        60000000 in 53.77 s over UDP (1.12 M/s)
sender          2734588 packets on two lines, 137114 dropped, 124319 sent late
receiver        65298 gaps, 3493 re-requests, behind 4.77% of the time
IDENTICAL: same book, same fills, same P&L
```

This is loopback on one machine, and the sender waits for a receiver that falls
far behind. It shows the recovery is correct. It says nothing about network speed.

### Two threads

`pipeline --threaded` puts a lock-free single-producer single-consumer queue
between reading and everything else. It's slower: about 7.2M msgs/s against 8.0
to 8.6M on one thread. The consumer is the bottleneck, and messages arriving through the
queue don't get the prefetch. A queue isn't free speed.

The queue itself moves 22.7 to 24.2M msgs/s, up from 16.0 to 18.7M, after fixing
its padding. The two indices were meant to sit on separate cache lines, but the
standard library constant for that says 64 bytes on Apple silicon and the real
line is 128, so both shared one.

## How it works

**Book** ([book.hpp](src/book.hpp), [flat_hash.hpp](src/flat_hash.hpp)). ITCH
executes, cancels and deletes carry a stock locate and an order number. A hash
table maps that number to a 16-byte record with the side and price-level index.
Backward-shift deletion keeps the table free of tombstones. Each symbol's sorted
side vectors are the only price index. Adds and removals of empty levels search
from the best price first, then use binary search for deeper prices. Reducing
an order on a surviving level needs no price search.

**Feed handler** ([engine.hpp](src/engine.hpp), [itch.hpp](src/itch.hpp)).
Single-threaded replays read the file in blocks and carry an unfinished
message into the next block. The threaded driver still maps the capture.
Fields are read with fixed offsets and `memcpy`, after one length check per
message. The strategy hangs off compile-time hooks, so a build without a strategy
contains no trace of them.

**Sequencer** ([mold.hpp](src/mold.hpp)). MoldUDP64: take the first copy of each
packet from either line, hold early ones, request what neither line delivered.
While a gap is open the book is known to be behind the market, and `gap()` says so.

**Queue position** ([sim.hpp](src/sim.hpp)). Each order stores its arrival
number. When ours joins, everything already at that price is ahead. From then on
every trade or cancel names the order it hit, so we know whether it moved us up.
Order numbers can't be used for this: on the real day 74% of new ones are lower
than one already seen.

**Order manager** ([oms.hpp](src/oms.hpp)). The position limit counts every order
that could still fill, including ones with a cancel in flight. Price collar, order
size, open orders and message rate are checked too. The kill switch trips by
hand, on a loss limit, on repeated rejects, or on any reply that doesn't match
what we sent. It cancels everything and stays off until someone resets it.

## Why believe it

- The book is compared after every message with a deliberately simple reference
  book, over 1.08M random messages, a share of them truncated or corrupted.
- It also matches an independent Python book on 20M messages of real AAPL data.
- Queue position is compared with a walk over an explicit queue after every one
  of 80,000 random events.
- The receiver gets 40 random sessions with 30% loss on each line and losses on
  the re-request path as well.
- A strategy that fires orders and cancels at random, with random delays, never
  gets the exchange's own count past our position limit. Afterwards both sides
  agree on position and open orders.
- Tests run on Linux (g++, clang) and macOS. Any undefined behaviour fails them.

## What it isn't

- **Not a live system.** There's no exchange connection. OUCH normally runs
  inside a SoupBinTCP session (login, heartbeats, sequencing), which isn't here.
- **Not a low-latency network stack.** Ordinary sockets. The obvious next step is
  the same handler behind `epoll`, `io_uring` and `AF_XDP` on isolated Linux
  cores, timed from packet to order.
- **Stale-feed protection isn't wired into the replay.** The order manager can
  block trading while the feed has a gap, and that is tested, but the simulated
  exchange runs on feed time, where a gap takes no time.
- **Our orders move nothing.** The simulator assumes nobody reacts to us. That is
  reasonable for 100 shares of INTC and wrong for real size. Trades against
  hidden orders are ignored.
- **Auctions are ignored**, apart from staying out of the open and the close.
- **Laptop numbers.** No pinned cores or hardware counters.

Formats follow Nasdaq's published ITCH 5.0, MoldUDP64 1.00 and OUCH 4.2
specifications. Not affiliated with Nasdaq.
