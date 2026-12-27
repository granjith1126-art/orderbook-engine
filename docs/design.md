# Design notes

How the engine works and why. Sections 1 to 5 cover v1, which defines the
behaviour; read them next to `include/obe/v1/order_book.hpp` and
`src/v1/order_book.cpp`. Sections 6 to 8 explain what each later version
changes, and the rest covers measurement, networking and tools.

## 1. The request flow

Every request goes through the same four steps:

1. **Validate.** Bad requests are rejected and change nothing.
2. **Match.** Trade against the opposite side, best price first, while the
   prices cross.
3. **Rest.** Any quantity left on a limit order is added to the back of its
   price level's queue. A market order's remainder is cancelled instead.
4. **Publish.** If the best bid or best ask changed, send one top-of-book
   event (never one per trade).

## 2. Data structures

```
bids_  std::map<Price, Level, std::greater<>>   begin() = highest bid
asks_  std::map<Price, Level, std::less<>>      begin() = lowest ask
Level  { std::list<Order> orders; Qty total_qty; }
index_ std::unordered_map<OrderId, Locator{side, price, list iterator}>
```

* `std::map` keeps prices sorted, so the best price is always `begin()`.
  Choosing the comparator per side means the matching loop is identical for
  buys and sells (it is a template over the map type).
* `std::list` gives FIFO order and, crucially, iterators that stay valid when
  other orders are added or removed. The index stores that iterator, so
  cancel is O(1) to find and O(1) to unlink.
* `total_qty` per level is kept up to date on every change, so top-of-book
  and depth queries never loop over orders.

## 3. Decisions worth defending in an interview

* **Integer prices.** Floating point cannot represent 0.05 exactly, and an
  order book compares prices constantly. Ticks/paise as `int64_t` are exact.
* **Trade at the maker's price.** The resting order set the price first; the
  incoming order agreed to pay at least that. This is the universal rule.
* **Modify semantics.** Reducing size at the same price keeps queue
  position (nobody is harmed). Increasing size or changing price goes to the
  back of the queue, otherwise traders could jump the queue cheaply. A
  re-priced order can trade immediately if it now crosses.
* **One top-of-book event per request.** A market order that sweeps five
  levels produces five trades but one best-bid/ask update, which is what a
  market-data consumer wants.
* **Events through a listener, not printing.** Keeps matching logic free of
  I/O. The benchmark uses a listener that does nothing.
* **A concept for the interface.** v2-v4 must satisfy `obe::OrderBook`, and
  the tests and benchmark are templates over it, so every version gets the
  same tests and the same benchmark for free.

## 4. Known limitations of v1 (fixed in later versions)

* Every new resting order allocates memory (list node, maybe a map node and
  a hash-map node). Allocation is slow and unpredictable, which shows up in
  the p99.99 latency. v3 preallocates everything.
* `std::map` and `std::list` nodes are scattered in memory, so walking them
  causes cache misses. v2/v4 use contiguous arrays.
* Virtual listener calls cannot be inlined. v4 makes the listener a template
  parameter.
* Not thread-safe by design: a matching engine normally runs one instrument
  on one pinned thread, which is faster than locking.
* No price bands. (Self-trade prevention, iceberg and stop orders came later: see
  section 12.)

## 5. How correctness is checked

* Rule-by-rule unit tests (price priority, time priority, partial fills,
  multi-level sweeps, market remainder, cancel/modify cases, validation,
  top-of-book events).
* A randomised test replays 200,000 generated requests and after every one
  checks the book is never crossed (best bid < best ask) and that the
  top-of-book agrees with the level totals.
* CI builds on GCC, Clang and MSVC and runs the tests again under
  AddressSanitizer and UndefinedBehaviorSanitizer.

## 6. v2: array price levels

v2 replaces the two `std::map`s with two `std::vector<Level>`, one slot per
possible price: `index = (price - min_price) / tick_size`. The best bid and
best ask are stored as indexes. When the best level empties, v2 scans towards
worse prices for the next non-empty slot. A counter of live levels lets it
skip the scan when a side becomes completely empty.

* **Why faster:** finding a level is arithmetic instead of a tree walk, and
  neighbouring prices sit next to each other in memory.
* **Cost:** memory grows with the price range, not the number of orders.
  Prices outside the range, or off the tick grid, are rejected with
  `PriceOutOfRange`, the same idea as an exchange's daily price band.
* **Correctness:** all v1 unit tests run on v2 unchanged, and
  `tests/test_differential.cpp` replays 300,000 random requests through both
  and requires identical events, one by one.

## 7. v3: no memory allocation while matching

v3 allocates all memory in its constructor and never again:

* **Order pool:** a `std::vector<Order>` with `max_orders` slots. Free slots
  form a stack (the "free list") linked through each order's `next` field.
* **Intrusive lists:** each price level stores the slot numbers of its first
  and last order, and each order stores its neighbours' slot numbers. Adding
  or removing an order only rewrites a few integers.
* **Fixed-size hash index:** `detail::OrderIndex` uses open addressing with
  linear probing, is kept at most half full, and deletes with backward
  shifting so no tombstones build up.
* **Proof:** `tests/test_no_allocation.cpp` replaces global `operator new`
  with a counting version and checks v3 makes zero allocations over 300,000
  requests (and that v1 makes thousands, so the counter really works).

**A lesson from the benchmark:** with room for 262,144 orders, the hash index
was 8 MB, larger than the CPU cache, and v3's median latency was worse than
v2's even though throughput was better. Every id lookup was a cache miss.
Sizing it to 65,536 orders (2 MB) fixed it. Bigger preallocation is not free;
it has to fit the cache.

## 8. v4: the last nanoseconds

* **Listener as a template parameter.** `BasicOrderBook<Listener>` calls the
  listener directly, so the compiler can inline it. With `NullListener` the
  event calls vanish. `v4::OrderBook` is `BasicOrderBook<EventListener>` for
  code that still wants the virtual interface.
* **Bitmap of non-empty levels.** One bit per price. Finding the next best
  level reads 64 prices per word and uses `std::countr_zero` /
  `std::countl_zero` (single CPU instructions) to find the first set bit.
* **Compact structs.** An order is 32 bytes (the price is implied by the level
  index), so two fit in a 64-byte cache line. A level is 24 bytes.
* **Compile-time sides.** `match<Side, HasLimit>` is instantiated four times,
  so the fill loop has no "is this a buy?" or "is there a limit?" branches.
* **Compact hash index.** `detail::CompactIndex` stores a 4-byte slot number
  per entry instead of a 16-byte `{id, slot}` pair, and reads the id back from
  the order itself. For 65,536 orders the table is 512 KB instead of 2 MB. The
  measurements behind this are in [windows-performance.md](windows-performance.md).

The results are in the README. The output of every version is identical.

## 9. How the benchmark is measured, and its limits

* The request stream is generated before timing starts, and is the same on
  every platform for a given seed.
* Each version first replays 200,000 warm-up requests.
* **Latency:** the CPU's time-stamp counter (`rdtsc`) is read before and after
  every request. Reading it costs about 24 ns, which is included.
  `steady_clock` was used at first, but on Windows it only ticks every 100 ns,
  longer than a typical request.
* **Throughput:** a second, fresh run with no per-request timing. Without
  the timer and its fences the CPU overlaps neighbouring requests, so
  1 / throughput is lower than the median latency.
* **Repeats:** the versions take turns and the median is reported, so a CPU
  that slows down as it heats up affects all of them equally.
* **Limits:** random synthetic orders, one instrument, a small book (about
  2,300 resting orders), and a shared machine. Real numbers would need
  recorded market data and an isolated core.

## 10. The TCP gateway and market data

```
obe_client --TCP--> obe_server: select() loop --bytes--> Gateway --calls--> v4 book
                                                  <--bytes--         <--events--
```

* **Binary protocol** (`net/protocol.hpp`): 1-byte type + fixed-size
  little-endian body. Fixed sizes make framing trivial: read the type, wait
  until that many bytes have arrived. Real exchanges use binary protocols for
  the same reason (no text parsing).
* **Gateway without sockets** (`net/gateway.hpp`): it is fed bytes and hands
  back bytes, so every rule is unit-tested without a network, including
  messages split across TCP packets.
* **Id mapping:** clients pick their own order ids; the gateway assigns
  unique internal ids, so two clients can both use id 1.
* **Private vs public:** fills, rests, cancels and rejects go only to the order's
  owner. Top-of-book updates and anonymous trade prints go to everyone. That is
  the split between an order-entry session and a market-data feed.
* **Cancel-on-disconnect:** a dropped client's resting orders are cancelled.
* **Single thread:** one `select()` loop handles every client in arrival order.
  No locks are needed, and arrival order is the "time" in price-time priority.
* **Measured:** round trip over localhost TCP (client -> server -> book ->
  client) is ~32 µs median on the cloud VM. Almost all of that is the kernel's
  network stack, over 600x the engine's own ~50 ns. That is why HFT systems use
  kernel-bypass networking (e.g. Solarflare/onload, DPDK) or FPGAs.
* **Message order:** private reports for a request arrive in the order the book
  produced them (fills, then rested), and the final Accepted or Rejected comes
  last, so a client knows a request is finished when it sees one.
* **Limits on clients:** orders above 10^12 shares are rejected, because level
  totals are 64-bit sums that a few huge orders could overflow. Connections
  beyond what `select()` can watch are refused.
* **Slow clients** (`net/server.hpp`): with one thread, a `send()` that waits for
  one client would make everyone wait. Client sockets are non-blocking, and what
  does not fit in the operating system's buffer goes to that client's own queue. A
  client with more than 4 MB waiting is disconnected and its orders are cancelled.
  A test connects a client that never reads and checks that another one is still
  answered. A production system would also publish market data over UDP multicast,
  so that the number of listeners costs nothing.

## 11. Order files and the market-data feed

`obe_replay` runs a stream of requests through the book without a network. The
requests come from the generator or a CSV file (`sim/order_csv.hpp`), and the
public feed can be written as CSV (`market_data_csv.hpp`): anonymous trades and
best bid/ask changes, with a sequence number so a reader can spot a gap.

Because the book has no clock, threads or randomness, the same input always
gives the same output. The tests check that v1 and v4 produce byte-identical
feeds. Real exchanges rely on this property for recovery: replaying the
request log rebuilds the exact state.

## 12. Self-trade prevention, iceberg and stop orders

These are in v1 (the readable reference) and v4 (the fast one), described by the
concept `AdvancedOrderBook`. The exact rules are at the top of
`include/obe/v1/order_book.hpp`. Exchanges differ in the details, so these are
the choices made here:

**Self-trade prevention.** Each order can carry an owner. When an incoming order
meets a resting one of the same owner, they do not trade; the book's `StpPolicy`
decides which is cancelled: the newest, the oldest, or both. Trades made before
that point stand. Orders without an owner trade with anyone.

**Iceberg orders.** Only the visible part counts in the price level's total and in
market data. When it is used up, the next part goes to the back of the queue:
hidden size does not keep time priority. An arriving iceberg trades with its full
quantity first. Reducing one takes from the hidden part first.

**Stop orders.** A stop waits outside the book. A buy stop triggers when a trade
happens at or above its stop price, a sell stop at or below.

* *Every* trade of the request counts, not only the last. A buy that sweeps from
  100 to 102 triggers a sell stop at 100.
* A triggered stop can trade and so trigger more stops. That chain runs inside the
  same request, one stop at a time: buy stops first, then the price reached
  first, then the oldest. Each step removes one stop, so it always ends.
* A stop whose price the last trade has already reached triggers on arrival.
* A waiting stop can be cancelled but not modified.

### Keeping v4 fast

Most orders use none of this, so the aim was to make plain orders pay almost nothing:

* **No bigger orders.** Owner (2 bytes) and kind (1 byte) use bytes that were
  padding. `Order` is still 32 bytes, two per cache line.
* **Hot and cold data apart.** Hidden quantity and stop limit price are in a second
  array, indexed by the same slot, that plain orders never touch.
* **One check.** Cancel and modify test `kind != Plain` once and leave the rest to
  a separate function. While no stop is waiting, the stop logic is one comparison
  per request and one per trade.
* **Rare code out of line.** Functions marked `OBE_COLD` are not inlined, so they
  do not take registers from the matching loop. Resting an iceberg is a separate
  template instantiation, so the plain version has no trace of it.
* **Still no allocation.** Waiting stops use slots of the same order pool, with
  their own price arrays and bitmaps.

### What it costs

The first attempts, before the single check and the separate iceberg code, were 4
to 12% slower than v4 before the change, depending on the run. The final one, on the README's workload
of plain orders:

| v4, median of 72 runs each | before | after |
|---|---|---|
| throughput | 31.8 M req/s | 31.3 M req/s (-1.6%) |
| p50 | 57.5 ns | 58.5 ns |
| p99 | 306 ns | 299 ns |

The two programs took turns on the same core, because the shared machine was
slower and noisier that day than when the README's table was measured. Only the
comparison means something here, not the absolute numbers.

v1, written for readability, lost more: 8% of its throughput in the same kind of
comparison.

### How it is tested

* Rule-by-rule tests on both versions (`tests/test_advanced_orders.cpp`).
* The differential test compares v4 with v1, event by event, on 300,000 random
  requests for each of the four policies.
* An accounting test follows each order's open quantity from the events alone. At
  the end it must equal what the book holds, hidden parts included, and no owner
  may have traded with itself.

## 13. The FPGA module

`fpga/rtl/top_of_book.v` keeps the best bid and ask in hardware. Its design, the
problems a pipeline brings, and how it is checked against the C++ engine are in
[fpga/README.md](../fpga/README.md).
