# orderbook-engine

[![CI](https://github.com/granjith1126-art/orderbook-engine/actions/workflows/ci.yml/badge.svg)](https://github.com/granjith1126-art/orderbook-engine/actions/workflows/ci.yml)

A limit order book and matching engine in C++20: the program at the centre of a
stock exchange that pairs buyers with sellers. It is built four times, from a
simple version that is easy to trust to one designed around the CPU cache. All
four are tested to produce exactly the same output.

* **43.6 million requests per second** on one core, **2.8x** the `std::map`
  version, with median latency down from 86 to 49 ns and p99 from 258 to 124 ns
  ([results](#benchmark)).
* **No memory allocation while matching** (v3 and v4), checked by a test that
  counts calls to `operator new`.
* **Every version checked against v1**, event by event, on random order streams.
* **TCP gateway** with a binary protocol, private execution reports and a public
  market-data feed.
* **Exchange order types:** self-trade prevention, iceberg and stop orders, added
  for about 2% of v4's speed ([how](docs/design.md#12-self-trade-prevention-iceberg-and-stop-orders)).
* **FPGA module in Verilog** that keeps the best bid and ask with a fixed latency of
  13 clock cycles, checked against the C++ engine in simulation ([how](fpga/README.md)).
* **212 tests** on Linux (GCC, Clang) and Windows (MSVC), and again under
  AddressSanitizer and UndefinedBehaviorSanitizer.

## Architecture

```
  obe_client ──TCP──> obe_server ──> Gateway ──┐          ┌──> private reports: fills, cancels, rejects
                      select() loop  decode,   │          │
                                     map ids   ├─> book ──┼──> public market data: trades, best bid/ask
  order generator ───────────────> obe_replay ─┤  v1..v4  │
  orders.csv ────────────────────>             │          └──> or a listener that prints, records, ignores
  order generator ──> obe_bench, obe_live ─────┘
```

Inside v4, the fastest book:

```
  price levels (array, one slot per tick)         order pool (preallocated, 32 bytes each)
  ┌───────┬───────┬───────┬───────┐               ┌────┬────┬────┬────┬────┬────┐
  │ 99990 │ 99995 │100000 │100005 │  head/tail ──>│ #7 │free│ #3 │ #9 │free│ #4 │  linked by slot number,
  └───────┴───────┴───────┴───────┘               └────┴────┴────┴────┴────┴────┘  oldest order first
  bitmap of non-empty levels: 1 0 1 1                          ^
  (finds the next best price 64 levels at a time)              │
  hash index: order id ──> slot, 4 bytes per entry ────────────┘  (cancel and modify)
```

| Version | Main idea | Removes |
|---|---|---|
| v1 | `std::map` of prices, `std::list` queues | nothing: the readable reference |
| v2 | Price levels in a flat array | the tree walk to find a price |
| v3 | Preallocated order pool, intrusive lists, fixed hash table | heap allocation |
| v4 | Compact layout, level bitmap, compile-time sides and listener | cache misses, branches, virtual calls |

## What it does

An exchange keeps, for every stock, a list of everyone who wants to buy
(bids) and sell (asks). When a buyer's price meets a seller's price, the
engine creates a trade. This project implements that core:

| Feature | Details |
|---|---|
| Order types | Limit (rests if not filled) and market (never rests; unfilled remainder cancelled) |
| Iceberg orders | Show only part of their quantity; each new part joins the back of the queue |
| Stop orders | Wait until their stop price trades, then become a market or limit order; one can trigger the next |
| Self-trade prevention | Orders of the same owner never trade: cancel the newest, the oldest, or both |
| Priority | **Price-time**: better price first, then earlier arrival (FIFO) |
| Trade price | Always the resting (maker) order's price |
| Partial fills | Both incoming and resting orders can fill partially |
| Cancel | O(1) lookup by order id |
| Modify | Reduce quantity at same price keeps priority; any price change or size increase loses priority (like real exchanges) |
| Validation | Rejects zero/negative quantity, non-positive price, duplicate live id, unknown id |
| Market data | Events for trades, rests, cancels, rejects, modifies, and best bid/ask (top of book) changes |
| Prices | Integers in ticks (e.g. paise), never floating point |

## Build and run

Needs CMake 3.20+ and a C++20 compiler (GCC 11+, Clang 14+, or Visual Studio 2022).
GoogleTest is downloaded automatically the first time you configure.

**Linux / macOS / Windows with Git Bash**

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure   # run the tests
./build/obe_demo                             # walk-through with printed events
./build/obe_bench                            # throughput + latency percentiles
./build/obe_live --rate 2000                 # live, auto-refreshing view of the book
./build/obe_replay --save-orders orders.csv --market-data feed.csv   # orders and feed as CSV
./build/obe_server &                         # matching engine over TCP (port 9000)
./build/obe_client --orders 6 --print        # send orders, print every reply
./build/obe_client --orders 50000            # round-trip latency over the network stack
```

**Windows with Visual Studio 2022 (Developer PowerShell)**

```powershell
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
.\build\Release\obe_demo.exe
.\build\Release\obe_bench.exe
.\build\Release\obe_live.exe --rate 2000
.\build\Release\obe_replay.exe --save-orders orders.csv --market-data feed.csv
.\build\Release\obe_server.exe              # leave running; then in a second window:
.\build\Release\obe_client.exe --orders 6 --print
```

Sanitizer build (GCC or Clang): add `-DOBE_SANITIZE=ON`.

### Replaying orders

`obe_replay` runs a stream of orders through the engine and writes the public
market data. The stream comes from the random generator or from a CSV file, which
can be written by hand to try a scenario:

```
type,id,side,price,qty             seq,event,side,price,qty,bid_price,bid_qty,ask_price,ask_qty
LIMIT,1,BUY,100,40          =>     1,TOP,,,,100,40,0,0
MARKET,2,SELL,0,10                 2,TRADE,SELL,100,10,,,,
                                   3,TOP,,,,100,30,0,0
```

Run it with `obe_replay --in orders.csv --market-data feed.csv`. The same orders
always give the same feed, byte for byte, with `--book v1` or `--book v4`.

Iceberg and stop orders and owners use two more columns, described in
[`sim/order_csv.hpp`](include/obe/sim/order_csv.hpp). `--advanced 1` generates a
stream that has them, and `--stp off|newest|oldest|both` sets self-trade
prevention. `obe_server` takes `--stp` too, and treats each connection as one owner.

## Benchmark

![Throughput and latency of v1 to v4](docs/latency.svg)

Each run is 1,000,000 requests after 200,000 warm-up requests: 45% limit, 5%
market, 40% cancel, 10% modify, with about 2,300 orders resting in the book.
Median of 15 runs, pinned to one core of a shared cloud VM (Intel Xeon 2.1 GHz,
2 MB L2 per core, GCC 13, `-O3`). Latencies include about 24 ns for reading the clock.
Both tables were measured before self-trade prevention, iceberg and stop orders
were added. Run side by side on this workload, v4 with them has 1.6% lower median
throughput and a 1 ns higher median latency, and v1 is 8% slower ([details](docs/design.md#what-it-costs)).

| version | throughput | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| v1 `std::map` | 15.5 M req/s | 86 ns | 157 ns | 258 ns | 442 ns |
| v2 array levels | 18.8 M req/s | 76 ns | 133 ns | 236 ns | 409 ns |
| v3 memory pool | 26.1 M req/s | 86 ns | 132 ns | 229 ns | 414 ns |
| v4 cache-friendly | **43.6 M req/s** | **49 ns** | **70 ns** | **124 ns** | **261 ns** |

The same benchmark on a Windows laptop (AMD Ryzen 5 7520U, 512 KB L2 per core,
Visual Studio 2022, median of 5 runs, pinned):

| version | throughput | p50 | p99 | p99.9 |
|---|---|---|---|---|
| v1 `std::map` | 11.9 M req/s | 120 ns | 311 ns | 491 ns |
| v2 array levels | 13.5 M req/s | 110 ns | 291 ns | 471 ns |
| v3 memory pool | 27.0 M req/s | 70 ns | 331 ns | 451 ns |
| v4 cache-friendly | **44.9 M req/s** | **60 ns** | **170 ns** | **341 ns** |

An early run on this laptop showed v4 no faster than v1. Finding out why led to a
fairer benchmark and a faster v4: see
[docs/windows-performance.md](docs/windows-performance.md).

A full round trip through the TCP gateway on localhost takes about 32 µs
(median). Nearly all of that is the operating system's network stack, which is
why trading firms use kernel-bypass network cards and FPGAs.

To measure it yourself and redraw the graph:

```bash
./build/obe_bench --runs 15 --cpu 2 --csv results.csv
python tools/plot_latency.py results.csv docs/latency.svg
```

Options: `--runs R` (default 5), `--orders N`, `--warmup N`, `--seed S`, `--cpu C`
(pin to a core), `--csv FILE`. [docs/design.md](docs/design.md#9-how-the-benchmark-is-measured-and-its-limits)
explains the method and its limits.

## Top of book on an FPGA

[`fpga/`](fpga/README.md) has a Verilog module that does what a trading firm's
hardware does with an exchange feed: take in every change of a price level and
keep the best bid and ask. It accepts a change on every clock cycle and answers in
exactly 13 cycles, using v4's bitmap idea in a pipeline. In simulation, all 43,712
best bid/ask updates of two 100,000-request runs are identical to the C++ engine's. The
open-source place-and-route tools give it 145 MHz on a Lattice ECP5 chip. It has
not been run on a board.

```bash
fpga/run.sh       # needs Icarus Verilog: apt install iverilog
```

## Project layout

```
include/obe/
  types.hpp               Price, Qty, OrderId, Side, RejectReason
  events.hpp              Trade, TopOfBook, EventListener (what the book reports)
  order_book_concept.hpp  C++20 concept: the API every book version must have
  v1/order_book.hpp       v1 book: std::map price levels + std::list FIFO queues
  v2/order_book.hpp       v2 book: flat array of price levels indexed by tick
  v3/order_book.hpp       v3 book: preallocated order pool, no allocation while matching
  v4/order_book.hpp       v4 book (header-only template): compact layout, level bitmap
  detail/order_index.hpp  v3 hash index: fixed-size open addressing (OrderId -> pool slot)
  detail/compact_index.hpp  v4 hash index: same, 4 bytes per entry
  market_data_csv.hpp     market-data feed as CSV
  net/protocol.hpp        binary wire protocol: fixed-size little-endian messages
  net/gateway.hpp         socket-free gateway: framing, id mapping, routing, market data
  net/server.hpp          TCP server: non-blocking select() loop around the gateway
  net/socket.hpp          tiny portable TCP wrapper (Winsock / BSD sockets)
  sim/order_generator.hpp realistic random order stream + apply() helper
  sim/order_csv.hpp       save and load order streams
  sim/level_changes.hpp   book events as changes of price levels, the FPGA's input
src/
  v1/order_book.cpp       v1 matching logic
  v2/order_book.cpp       v2 matching logic
  v3/order_book.cpp       v3 matching logic
  net/protocol.cpp        encode / decode
  net/gateway.cpp         gateway logic
  net/server.cpp          server loop
  sim/order_generator.cpp generator implementation
  sim/order_csv.cpp       order file reading and writing
tests/                    rule tests run on every version, differential, allocation, replay, network tests
bench/                    latency/throughput benchmark
tools/plot_latency.py     draws docs/latency.svg from benchmark CSV (no dependencies)
apps/demo.cpp             readable demo that prints the ladder after each step
apps/live_view.cpp        live terminal view: top 10 levels, recent trades, stats
apps/replay.cpp           generate or load orders, write the market-data feed
apps/gateway_server.cpp   TCP server program
apps/gateway_client.cpp   test client: sends generated orders, measures round trips
apps/fpga_feed.cpp        writes the input of the FPGA simulation
fpga/                     Verilog top-of-book module, testbenches, synthesis script
docs/design.md            how and why it is built this way
docs/windows-performance.md  a performance investigation, from symptom to fix
```

## Limits and possible next steps

* One instrument per book and one thread, by design. Real exchanges scale by
  running one engine per group of instruments.
* The benchmark uses synthetic orders, not recorded market data.
* The FPGA module covers the best bid and ask only: no network decoder, no order-id
  table, and no board yet.
* Self-trade prevention, iceberg and stop orders are in v1 and v4 only. v2 and v3
  are kept as steps in the performance story.
* Not implemented: price bands, and recovery from a saved request log.

[docs/design.md](docs/design.md) walks through the design and the reasoning
behind each choice.
