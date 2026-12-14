# Design notes (v1)

This document explains how the v1 engine works and why. Read it next to
`include/obe/v1/order_book.hpp` and `src/v1/order_book.cpp`.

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
* No self-trade prevention, no price bands, no iceberg/stop orders yet.

## 5. How correctness is checked

* 27 rule-by-rule unit tests (price priority, time priority, partial fills,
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

Result (see README): v1 -> v4 is 11.2 -> 31.9 million requests/sec and p99
379 -> 205 ns, with identical output.

## 9. How the benchmark is measured, and its limits

* The request stream is generated before timing starts.
* Each version first replays 200,000 warm-up requests.
* Latency: `steady_clock` around every request. Reading the clock costs ~28 ns
  and is included; a production setup would use the CPU's cycle counter
  (`rdtsc`) and a dedicated, isolated core.
* Throughput: a second, fresh run with no per-request timing.
* Run several times and take the median: a shared VM is noisy.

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
  client) is ~37 µs median on the cloud VM. Almost all of that is the kernel's
  network stack, about 400x the engine's own ~80 ns. That is why HFT systems use
  kernel-bypass networking (e.g. Solarflare/onload, DPDK) or FPGAs.
* **Message order:** private reports for a request arrive in the order the book
  produced them (fills, then rested), and the final Accepted or Rejected comes
  last, so a client knows a request is finished when it sees one.
