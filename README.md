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

Apple M2 Pro laptop, Apple clang 17, `-O3`, no core pinning, file in the page
cache. Real day: NASDAQ, 07/30/2019.

### The book

Full day, every build replayed several times in alternation:

| build | throughput | p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|
| sorted vectors | 7.2 to 8.0 M msgs/s | 83 ns | 500 to 542 ns | 1.3 to 2.0 µs |
| + prefetch, no table growth | 8.6 to 9.5 M msgs/s | 42 ns | 375 ns | 0.54 to 0.63 µs |
| **+ block reads, one price index** | **14.8 to 16.3 M msgs/s** | **42 ns** | **250 to 292 ns** | **0.42 to 0.58 µs** |

With the imbalance strategy, risk gate and instant matching attached
(`pipeline`): 13.7 to 14.0 M msgs/s. The day ends with 0 live orders and 0
anomalies, from a peak of 1.96M live orders. How it got here, each step found by
measuring:

1. **Sorted vectors instead of trees** (+40%). The first version kept price
   levels in `std::map`. Profiling a real day showed the cost was creating and
   destroying levels: 44% of messages are adds and 42% are deletes. Levels come
   and go near the best price, so a vector with the best price at the back only
   moves a short tail.
2. **Prefetching a few messages ahead** (+14 to 20%). Nearly every message is one
   lookup in a table of millions of orders, so the book waits on memory. The
   handler starts loading the slots for the next 8 messages early. The UDP path
   doesn't do this yet: it handles each message as the sequencer delivers it.
3. **No table growth during the day.** A price-level hash table used to double in
   mid-session, which stopped everything for about 9 ms, once.
4. **Reading the file in 1 MiB blocks instead of mapping it** (+45%). Mapping
   8 GB cost about a million page faults a run. This makes the *replay* faster. It
   says nothing about a live feed, which has no file.
5. **Dropping that price-level table altogether** (+13%). The sorted vectors were
   already an index. Checking the best eight levels first finds 78% of prices
   without a search.

Tried and dropped: storing keys next to values in the order table (no gain),
grouping consecutive order numbers together (8% slower, longer probe chains), and
caching the opposite index in the queue (no gain).

Latency is sampled on 1 message in 64 and includes about 2 clock reads. The
clock ticks every 41.7 ns, so "42 ns" means "one tick or less". Reads and
prefetches run outside the timed section; throughput includes them.

### How much does realism change a backtest?

The same market maker (joins the best bid and offer with 100 shares, limit 300)
on INTC, CSCO, MU, AAPL and MSFT, in one pass over the day. Every order goes
through the order manager and out as OUCH bytes:

| assumptions | fills | P&L | price move after a fill |
|---|---:|---:|---:|
| always first in line, instant, no fees | 25,723 | -$4,172 | -$0.0021 |
| + real queue position | 5,492 | -$622 | -$0.0016 |
| + 20 µs each way | 7,413 | -$1,321 | -$0.0030 |
| + fees and rebates | 7,413 | -$228 | -$0.0030 |
| + worst-case position limit | 7,352 | -$453 | -$0.0031 |

- **Queue position removes 4 out of 5 fills.** Most of the time the price moves
  before our turn comes.
- **Delay adds fills, and they're bad ones.** They're the orders we had already
  tried to cancel. The average loss in the second after a fill nearly doubles.
- **A strategy can't police its own limit.** In the first row it reached 348
  shares against its limit of 300, because it only counts fills it has heard
  about. The order manager counts everything that could still fill.
- The strategy loses money, as a strategy this simple should. It's here to give
  the simulator something to price. One day and five stocks say nothing about
  profitability, and the fee ($0.0030), rebate ($0.0020) and delay are
  assumptions set by flags, not a real fee schedule.

### Losing packets on purpose

`udp_replay` sends the capture over two UDP lines that each drop and reorder
packets at random, runs the book and the strategy off what arrives, sends every
order as OUCH bytes, then compares with a plain file replay:

```
messages        40000000 in 35.98 s over UDP (1.11 M/s)
sender          1840640 packets on two lines, 92727 dropped, 83774 sent late
receiver        59188 gaps, 2720 re-requests, behind 7.37% of the time
IDENTICAL: same book, same fills, same P&L
```

With `--pull-quotes` it trades the way a live system has to: if a hole stays open
for 1 ms, or the line goes quiet, heartbeats included, every order is pulled and
new ones are refused until the feed is whole. At 20% loss per line that happened
3,491 times in 30M messages. The book still matches; the trades no longer do,
because pulling quotes depends on real time.

This is loopback on one machine, and the sender waits for a receiver that falls
far behind. It shows the recovery is correct. It says nothing about network speed.

### Two threads

`pipeline --threaded` puts a lock-free single-producer single-consumer queue
between reading and everything else. It's slower: about 7.9M msgs/s against 14M
on one thread. The consumer is the bottleneck, and messages arriving through the
queue get neither the prefetch nor the block reader. A queue isn't free speed.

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
- One trade can't fill two of our orders with the same shares, a quote rejected in
  a halt is sent again afterwards, and positions close out with the order-size
  limit in force. Each of those was a bug once, and has a test now.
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
- **Our orders move nothing.** The simulator assumes nobody reacts to us. That is
  reasonable for 100 shares of INTC and wrong for real size. Trades against
  hidden orders are ignored.
- **Auctions are ignored**, apart from staying out of the open and the close.
- **Laptop numbers.** No pinned cores or hardware counters.

Formats follow Nasdaq's published ITCH 5.0, MoldUDP64 1.00 and OUCH 4.2
specifications. Not affiliated with Nasdaq.
