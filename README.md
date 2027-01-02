# matching-engine-cpp

A low latency limit order book matching engine in C++20. Price time priority, five order types, and no allocation on the hot path. It's tested event for event against a deliberately naive reference book.

This is a rewrite of my Java [order-book-engine](https://github.com/vaibenz/order-book-engine) with the same semantics but a different design. The two benchmarks share a bit for bit port of `java.util.Random`, so both engines replay the exact same 2 million command stream. On seed 42 they produce the same mix, the same 744,665 trades and the same 19,020,102 lots of volume, which is a nice cross language check that they agree.

It also reads the real thing. `itch_replay` streams a Nasdaq TotalView-ITCH 5.0 day file and rebuilds the full depth, order by order book of every stock on the exchange, and `mm_backtest` runs a passive market making strategy on those books with queue position and latency modelled.

* **ITCH 5.0:** zero copy parsing at about 95M messages a second, and books for every stock rebuilt at about 160 ns per message with millions of live orders. On a full real Nasdaq day, 368 million messages and 8,695 stocks in 113 s on one laptop core including gzip decompression, with zero unknown references or overfills.
* **Tested against the engine:** engines for 40 stocks publish an ITCH feed the way an exchange does, and the rebuilt books must match theirs (levels, quantities, order counts and queue order) after every message.
* **Backtest:** fills respect queue position and latency, and every fill is marked out at 100 ms, 1 s and 10 s to measure adverse selection.

## Market data: rebuilding Nasdaq's book from ITCH

```bash
curl -O "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/01302019.NASDAQ_ITCH50.gz"   # a full trading day, a few GB
./build/itch_replay 01302019.NASDAQ_ITCH50.gz --top 10
./build/mm_backtest 01302019.NASDAQ_ITCH50.gz --symbols AAPL,MSFT,AMZN,NVDA,TSLA --latency-us 50
```

ITCH never sends a book. It sends events: an order was added, part of it executed, part of it cancelled, it was deleted, it was replaced by a new order. Rebuilding the book means applying every event, for every stock at once, in order, which means tracking every live order on the exchange.

The replay prints how many feed anomalies it met (unknown references, counting an order named under another stock's locate, overfills, duplicate adds and the like) and how many books end locked or crossed. A clean day has none, so `--strict` turns any of them into exit status 1; CI replays a synthetic day that way, through both the prefetching and the plain path.

```
BookBuilder
 ├── RefIndex        order reference -> slot: pages of 64K entries, allocated and freed as orders come and go
 ├── orders_         slab of BookOrder, linked into one FIFO per price level by 32 bit indices; a finished order's slot is reused
 └── books_[locate]  per stock: bids and asks as vectors sorted with the best price at the back
```

* **Paged direct index instead of a hash map.** Nasdaq hands out order references in increasing order through the day, so a reference maps straight to a slot through a page table. There's no hashing and no probing, and orders that arrived close together sit close together in memory. A page is freed when its last order goes.
* **Software prefetching.** Most messages touch an order that is not in cache, since millions are live. Messages arrive in large chunks, so while message *i* is applied, the index slot for message *i + 16* and the order for message *i + 8* are already being loaded.
* **Best price at the back.** Almost all activity is at or near the touch, so a level is found by scanning a few entries from the back of a sorted vector, and adding or removing a level there moves only a handful of elements.
* **Streaming.** Files are read in 16 MB chunks, gzip is decompressed on the fly with zlib, and a message split across two reads is carried over. The day never has to fit in memory. A truncated, padded or empty file (a gzip stream that ends early, bytes after the last gzip member that are not another member, a cut off last message, or zero bytes) is an error, never a silently shorter day: both tools print what went wrong and exit with status 1. A damaged gzip file (a bad checksum or block) is an error too, and the message carries zlib's reason.

Results on a 30 million message synthetic session (1,000 stocks, about 3 million live orders at the end; `itch_replay --synthetic`), 2 vCPU cloud VM:

| | |
|---|---|
| framing and parsing only | about 95M messages/s |
| full book rebuild with an open addressing hash map (the engine's `IdMap`) | 312 ns per message |
| paged direct index | 245 ns per message |
| plus two stage prefetch | **about 160 ns per message (6.2M messages/s)** |

A third prefetch stage for an order's queue neighbours was measured too and made no difference, so it isn't there.

### A real day: Nasdaq, 30 January 2019

The full TotalView-ITCH 5.0 file for 30 January 2019 (4.35 GB compressed, 11.2 GB of messages), replayed on my laptop under WSL 2:

| | |
|---|---|
| messages | 368,366,634 |
| stocks with order activity | 8,695 |
| peak live orders | 1,742,866 |
| live orders at the close | 0 |
| unknown references, overfills, duplicate adds | **0, 0, 0** |
| books locked or crossed at the end | 0 |
| end to end, file on the Linux disk | **113 s (3.3M messages/s, 307 ns per message)** |
| end to end, file on the Windows drive | 294 s (1.3M messages/s, 799 ns per message) |

The correctness line is the one that matters. Over 368 million messages, every cancel, execution, replace and delete referred to an order the rebuilt book knew about, with enough shares left, and no reference was ever added twice. Any mistake in the replace logic, the partial cancels or the index would show up there. Every order is gone by the end of the day, as it should be.

Both times include decompressing all 11.2 GB on one thread, so they are not directly comparable with the synthetic numbers above, which read an uncompressed file. Moving the file from the Windows drive (which WSL reads through a slow translation layer) to the Linux disk cut the run from 294 s to 113 s. That run was almost entirely CPU (110 s user, 3 s system): one core decompressing and rebuilding every book of the day in under two minutes.

The busiest books that day:

| stock | messages | shares traded | VWAP |
|---|---|---|---|
| QQQ | 3,642,138 | 8,410,091 | 164.80 |
| SPY | 3,320,062 | 16,641,333 | 266.50 |
| IWM | 2,080,796 | 3,504,052 | 147.17 |
| AMD | 1,999,543 | 32,017,288 | 22.26 |
| AAPL | 1,791,263 | 9,820,785 | 163.26 |

The messages column was measured when a replace (U) counted as two messages of its stock, one for the order it removes and one for the order it adds. It now counts once, so a rerun prints lower counts for these stocks; the 368,366,634 total always counted each message once. Likewise, shares traded and VWAP were measured when an execution marked non printable counted too. Those come from the opening and closing crosses, where the buy and the sell orders each get an execution for the same shares, and the ITCH specification says to leave them out of volume, which the replay now does, so a rerun prints fewer shares traded for these stocks.

### How it's tested

`tests/test_itch.cpp` checks the fields of every message type I write, the framer at every split point (and that it refuses a message too short to hold the 11 byte common header), and hand written scenarios for partial cancels, executions, replaces and deletes. It also replays a synthetic day through `on_batch`, the prefetching path the tools use, in batches of random size, and checks it leaves exactly the books, queues and counters of applying one message at a time. The main test is differential. `SyntheticSession` runs one matching engine per stock and translates its events into ITCH the way an exchange does:

| engine event | ITCH |
|---|---|
| order rests | `A` or `F` with the resting quantity only |
| resting order is hit | `E` or `C` on the resting order (the aggressor gets nothing) |
| cancel | `D` |
| quantity cut at the same price | `X` for the difference |
| price change that doesn't trade | `U` with a new reference |
| price change that trades | `D`, then `E` per maker, then `A` for any remainder |

The builder sees only the feed. After every message batch, the stock that changed must match its engine: every level, quantity and order count, and the queue order of the top levels (the full queue every 16 steps). That runs for 3 seeds × 60,000 commands over 40 stocks, and the feed must have none of the anomalies `--strict` fails on, since the builder skips a message for no shares and the books would still match. To check the test itself, I planted two bugs in the builder (ignoring partial cancels, and adding orders to the front of the queue), and each was caught within 70 commands.

## Market making backtest

`include/me/itch/backtest.hpp` quotes one lot at the best bid and one at the best ask, follows the touch, and stops adding to a side at an inventory limit. The strategy is deliberately simple. The point is the fill model, because that's where most backtests of passive strategies flatter themselves:

* **Queue position.** When the quote joins a level, every share already resting there is ahead of it, and those shares only go away when those exact orders (known by arrival sequence) trade or cancel. With nothing left ahead, an execution against an order that arrived after ours means the aggressor would have reached us first, so we fill instead. An execution at a worse price on our side means it swept through our level.
* **Latency.** Every quote, cancel and replace takes effect a configurable time after the decision, and the old quote can still be hit while it's being moved. Changes reach the exchange in the order they were decided, each on time: a decision made while an earlier one is still on its way never holds that one back. A quote arrives as a post only order, so if the other side moved onto its price while it was on its way, it is rejected instead of resting there. The inventory limit counts what can still fill before a change lands: a quote is moved only if what is left of the live quote and every quote still on its way could all fill and leave room for one more lot, and pulled otherwise. Checking the inventory alone let a quote filled while being moved be followed by the moved one, a lot past the limit.
* **A replace is one change.** An ITCH U removes an order and adds its replacement at the back of the queue. The strategy sees both at once, never the book in between, where an order alone at the touch would look like the touch moving away and coming back and pull a quote from the front of its queue.
* **Markouts.** For each fill, the mid price 100 ms, 1 s and 10 s later shows how much of the fill was adverse selection.

The assumptions are stated, not hidden: our orders are too small to change anyone's behaviour, queues are strict price time (no hidden orders jump ahead), and the maker rebate is flat per share. `tests/test_backtest.cpp` pins the fill model on feeds where the answer can be worked out on paper (queue position, fills from behind, trade throughs, the inventory limit and markouts, each on both the bid and the ask, plus latency, two changes landing between the same two messages, where the later decision must be the one in force, a quote rejected because the other side moved onto its price before it arrived, a quote filled while being moved that must not take the inventory past the limit, a partly filled quote that is moved because only what it has left counts toward that limit, a pull still on its way that counts for nothing there, no quoting before the 09:30 start or after the stop, no quoting or marking on a locked book, and a stock not asked for that must neither be quoted nor move our quotes). The markout averages `mm_backtest` prints are checked to be per share, over only the fills each horizon has reached. A round trip checks the spread, rebate and net pnl columns to the cent. Planting a queue position bug or removing latency each breaks those tests. On top of those, a whole synthetic day for 20 stocks runs at three latencies with a tight inventory limit, checking that the inventory never passes the limit, no single fill is larger than one lot, the inventory and cash are exactly the sum of the fills, and replaying through `on_batch` (the prefetching path `mm_backtest` uses) gives the same fills as one message at a time. Letting a fill from behind take the aggressor's whole size instead of what is left of the quote is caught only there.

Symbols are matched as Nasdaq lists them, in upper case, so `--symbols aapl` asks for `AAPL`. A stock whose first orders come before its directory message is matched once that message names it, rather than written off as not asked for. A requested symbol with no order activity in the file is named on stderr instead of silently missing from the table, a symbol longer than ITCH's 8 characters is refused before the replay starts, and a run where none of the symbols traded exits with status 1. An option given twice (`--lot 100 ... --lot 200`, or a second `--symbols`) is refused too, rather than the last one quietly winning.

On synthetic flow the P&L means nothing, because the flow is random. On the real day (30 January 2019, one lot of 100 shares, inventory limit 500, 50 µs latency, $0.002 per share rebate):

| stock | fills | shares | spread P&L | rebates | net P&L | markout, cents/share at 100 ms / 1 s / 10 s |
|---|---|---|---|---|---|---|
| AAPL | 10,551 | 724,781 | -3,997 | +1,450 | -2,548 | -0.24 / -0.28 / -0.50 |
| MSFT | 11,886 | 793,390 | -2,807 | +1,587 | -1,220 | -0.22 / -0.24 / -0.30 |
| NVDA | 12,439 | 387,162 | -1,244 | +774 | -469 | -0.21 / -0.32 / -0.39 |
| TSLA | 3,031 | 186,015 | -1,801 | +372 | -1,429 | +0.79 / +0.69 / +0.83 |
| AMZN | 2,072 | 136,435 | -635 | +273 | -362 | +2.24 / +0.20 / -4.86 |
| **total** | | **2,227,783** | **-10,484** | | **-6,028** | |

This table was measured before a replace reached the strategy as one change and before a quote being moved counted against the inventory limit (both above), so a rerun on that day will differ a little.

It loses money, and the markouts say why. In the three liquid, one cent wide names, fills are followed by the price moving against us, a little more the longer you wait: that is adverse selection. We get filled mostly when someone better informed wants to trade, and the rebate covers only part of it. This is the expected result for a quote that never leans on inventory or steps back when the book thins, and it's exactly what a backtest with optimistic fills (no queue, no latency) would hide. In AMZN the price at first moves our way and then, by 10 s, hard against us, the pattern of fills just before a move. TSLA is the odd one out: fills were followed by moves in our favour, yet it still lost, most likely on inventory held at the limit through the day's trend and marked at the last mid. Making this strategy profitable is the next step, not a claim.

## Design

```
OrderBook<Listener>
 ├── bids_, asks_     : vector<Level>   one level per tick, indexed by price ("price ladder")
 ├── bid_bits_, ...   : PriceBitmap     1 bit per price + 1 summary bit per 64 words
 ├── pool_            : OrderPool       slab of Order structs, intrusive free list
 └── ids_             : IdMap           order id -> pool index, open addressing

Level:  head ⇄ order ⇄ order ⇄ tail    FIFO, 32 bit index links, total qty, count
```

* **Price ladder.** Finding the level for a price is one array index, not a tree walk. Prices are integer ticks in `1..max_price` and quantities integer lots in `1..2^31 - 1` (`kMaxQty`), so matching never touches floating point and no level total can overflow.
* **Two level bitmap** for "next non empty level above/below p". When the touch empties, the new best is a couple of `ctz`/`clz` instructions per 4,096 ticks instead of a tick by tick scan, so a sparse book costs about the same as a dense one. It's also used for depth and FOK liquidity checks.
* **Order pool.** Orders live in one slab and link to each other with 32 bit indices (half the size of pointers, and the slab can grow without invalidating anything). After warmup nothing on the hot path calls the allocator. Growth stops at 2^32 - 1 slots, the most a 32 bit index can name with one value kept for "none", and past that the pool throws `std::length_error` rather than wrap its size.
* **Flat id map.** Open addressing with linear probing, Fibonacci hashing (order ids are often sequential) and backward shift deletion, so heavy cancel traffic never leaves tombstones behind.
* **Listener as a template parameter.** Events are delivered through static dispatch, so with the default `NullListener` the whole event path compiles away.
* **Single threaded core,** like most exchange matching engines. Commands are serialised onto one thread, which keeps matching deterministic and lock free. `bench/pipeline.cpp` shows the usual way to feed it: a gateway thread writes 32 byte wire commands into a lock free SPSC ring.

### Order types and commands

| Type | Behaviour |
|---|---|
| `Limit` | matches up to its price, remainder rests |
| `Market` | matches at any price, remainder cancelled |
| `IOC` | matches up to its price, remainder cancelled |
| `FOK` | fills completely up to its price or does nothing (book untouched) |
| `PostOnly` | rests, rejected if it would take liquidity |

`submit`, `cancel` and `modify`. Reducing quantity at the same price keeps queue priority. A price change or a quantity increase loses priority, and a limit order may trade immediately if it now crosses. A post only order stays post only: a modify that would make it cross is rejected (`PostOnlyWouldTake`) and the order keeps its price, quantity and place in the queue. Trades always print at the resting order's price.

## Testing

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./build/tests
```

123 cases, no external test framework (`tests/check.hpp` is 81 lines, and a case that throws fails by name instead of aborting the run). The ITCH and backtest tests are described above, and `tests/test_file_reader.cpp` reads real raw and gzip files across the 16 MB chunk boundary and checks that truncated and empty ones are rejected.

* **Scenario tests** cover price time priority, partial fills, sweeps, every order type, cancels from the middle of a queue, the modify priority rules, input validation, and queries for a price off the ladder.
* **Differential test.** 300 random streams of 2,000 commands go through both the real book and `ReferenceBook`, which keeps one flat vector and linear scans everything. Events must match after every command, and so must what each command returns (the quantity a submit filled, whether a cancel or modify applied), and depth must match every 16 commands. On top of that, `OrderBook::check_invariants()` audits the ladder book's internals after every command: queue links, level totals and counts, the occupancy bitmaps, the cached best bid and ask, the id index and the pool's live count, plus a book that is never crossed. A failure then points at the exact command that broke the bookkeeping instead of the next depth sample. The streams mix every order type with bad prices, bad quantities, duplicate ids, and cancels and modifies on live, filled and unknown orders. A further 200 streams let the mid wander over the whole ladder and clamp prices into it, so orders rest and trade on the first and last tick, where the empty ask sentinel and the bitmap searches past either end live; a planted off by one in the bitmap's last word slipped past the original streams and is caught there at seed 2.
* **Structure fuzz tests** check `IdMap` against `std::unordered_map`, `PriceBitmap` against `std::set`, including word and summary boundaries, the ITCH `RefIndex` against `std::unordered_map` with pages emptied, freed and refilled, and each side's sorted `LevelSide` against `std::map`, through both its top of book scan and its binary search (`tests/test_ref_index.cpp`).
* **`java.util.Random` port:** the benchmark's `JavaRandom` is checked against values a JVM printed for the same seeds and calls, including bounds near 2^31 where Java's rejection loop draws again, since the matching seed 42 trade count above depends on it. The `[commands] [seed]` arguments of `bench` and `pipeline` are checked too: a count must be a positive whole number of at most 2^31 - 1, the most the generator can index with Java's 32 bit `nextInt`.
* **SPSC ring:** 2 million values through a 64 slot ring across two threads, every value checked in order, and `size_approx()` read while both sides move.
* **Sanitizers:** `-DME_SANITIZE=ON` builds the tests with ASan and UBSan, and `-DME_TSAN=ON` with ThreadSanitizer (the two cannot share a build). CI runs gcc and clang in Debug and Release, plus both sanitizer builds. The ThreadSanitizer build is the one that checks the ring's memory ordering: with the producer's release store planted as relaxed, every plain test still passes on x86, and ThreadSanitizer reports the data race on the slot.

**A test that didn't catch a bug.** I planted a one lot error in the level total on same price modifies to check the differential test would catch it, and it didn't. Target ids were drawn uniformly from every id ever used, so about 98% of modifies hit dead orders. Depth was also only compared at the end of a stream, by which time the bad level had usually emptied. Now targets are biased toward recent orders, some modifies deliberately keep their price, and depth is compared during the stream. The planted bug is caught at seed 14.

## Benchmark

```bash
./build/bench 2000000 42      # single thread, ladder vs std::map baseline
./build/pipeline 2000000 42   # two threads through the SPSC ring
```

The flow is the Java engine's: about 55% limit orders near the touch, 25% cancels, 10% modifies, 7% IOC and 3% market, around a random walk mid price. It's generated up front, so random number generation isn't timed. Latency is measured per command with `rdtscp`. The timer itself costs about 21 ns and is **not** subtracted.

`MapBook` is the textbook design (`std::map` of levels, a `std::list` per level, `std::unordered_map` from id to iterator). It passes the same differential test, the streams over the ends of the ladder included, and exists as a baseline.

Results on a 2 vCPU cloud VM (Xeon @ 2.1 GHz, Firecracker), pinned to one core, three runs:

| 2M commands, seed 42 | throughput (M cmd/s) | p50 | p99 | p99.9 |
|---|---|---|---|---|
| **this engine** | 32 to 34 | 74 to 87 ns | 190 to 245 ns | 390 to 430 ns |
| `std::map` baseline | 10.6 to 11.2 | 118 to 127 ns | 390 to 430 ns | 650 to 710 ns |
| Java engine (same VM, JDK 21) | 9.3 | 129 ns | 435 ns | 774 ns |

How it got there, on the same flow:

| step | throughput |
|---|---|
| ladder book with `std::unordered_map` for ids | 20.7M cmd/s |
| open addressing id map | 35.9M |
| two level bitmap | unchanged on this flow (see below) |

The bitmap doesn't help the dense flow, because levels near the touch are all occupied and a linear scan finds the next one in a step or two. It matters on a **sparse book**. In the bench's sparse case, asks sit 1,000 ticks apart and every command moves the touch. The tick scan managed 0.17M cmd/s with a 27 µs p99. With the bitmap it does about 41M cmd/s with a p99 around 150 to 340 ns.

On that sparse case the `std::map` book has lower throughput (17 to 26M) but a slightly *better* p50 and p99 latency than the ladder. With only 16 live levels spread across a large array, every level the ladder touches is its own cache line, while the map's 16 nodes stay hot. A price ladder trades memory for speed, and the trade is best when the book is dense around the touch, which is the normal case for liquid instruments.

**Two threads through the ring** (`pipeline`):
* **Flood:** about 26M cmd/s end to end, with the same 744,665 trades.
* **Paced** at one command per µs: one way latency from gateway push to command applied is about 420 to 570 ns at p50.

The tail is not meaningful on this machine. p99 swings from 7 µs to 350 µs between runs, because the VM shows non zero steal time and the hypervisor deschedules a vCPU every so often. Measuring it properly needs isolated cores.

The maximum per command latency (tens of µs to about 1 ms) is the same story, plus first touch page faults on a freshly constructed book.

## Files

```
include/me/order_book.hpp   the book
include/me/price_bitmap.hpp next level search
include/me/id_map.hpp       open addressing id -> index
include/me/order_pool.hpp   order slab + free list
include/me/spsc_ring.hpp    lock free single producer / single consumer queue
include/me/wire.hpp         32 byte binary command
include/me/map_book.hpp     std::map baseline
include/me/itch/            ITCH 5.0 messages, framer, writer, book builder, file reader, backtest
tools/itch_replay.cpp       rebuild every book from a day file, or write a synthetic session
tools/mm_backtest.cpp       market making backtest on a day file
bench/                      flow generator (java.util.Random port), benchmarks
tests/                      scenario, differential and fuzz tests
```

## What I'd add next

* Inventory skew and spread conditions in the strategy, measured against the 30 January 2019 baseline above, then checked on other days so it isn't fitted to one
* Time the replay on uncompressed data, to separate the book from decompression
* Fees beyond a flat rebate
* An exchange around the engine: binary order entry over TCP and market data over UDP multicast, with gap recovery from a journal

* Prefault and `mlock` the ladder and pool so the first commands don't take page faults
* Self trade prevention, and stop and iceberg orders
* A sliding price window, so the ladder covers only a band around the mid and memory doesn't grow with `max_price`
* Run the pipeline on isolated cores to get a real tail latency number

---

If something here is unclear, broken, or just wrong, feel free to open an issue. I'm always happy to chat about it.
