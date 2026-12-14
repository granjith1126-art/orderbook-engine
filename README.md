# orderbook-engine

A limit order book and matching engine written in C++20, built step by step
from a simple, obviously-correct version towards a low-latency one, with tests
and benchmarks at every step.

> Status: **v1 to v4 complete**, each with unit tests, a differential test
> against v1, and benchmarks (see [Roadmap](#roadmap)).

## What it does

An exchange keeps, for every stock, a list of everyone who wants to buy
(bids) and sell (asks). When a buyer's price meets a seller's price, the
engine creates a trade. This project implements that core:

| Feature | Details |
|---|---|
| Order types | Limit (rests if not filled) and market (never rests; unfilled remainder cancelled) |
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
.\build\Release\obe_server.exe              # leave running; then in a second window:
.\build\Release\obe_client.exe --orders 6 --print
```

Benchmark options: `--orders N` (default 1,000,000), `--warmup N`, `--seed S`,
and `--csv results.csv` to append a summary row (used later for the latency
graph comparing versions). Sanitizer build: add `-DOBE_SANITIZE=ON`.

## Benchmark

![Throughput and latency of v1 to v4](docs/latency.svg)

1,000,000 requests after 200,000 warm-up requests; mix of 45% limit, 5% market,
40% cancel, 10% modify; about 2,600 orders resting in the book. Median of 5 runs,
pinned to one core of a shared 4-core cloud VM (GCC 13, `-O3`). Latency numbers
include ~28 ns of clock-reading overhead. Run it on your own machine for real numbers.

| version | throughput | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| v1 `std::map` | 11.2 M req/s | 111 ns | 216 ns | 379 ns | 594 ns |
| v2 array levels | 16.0 M req/s | 89 ns | 158 ns | 279 ns | 455 ns |
| v3 memory pool | 24.2 M req/s | 84 ns | 132 ns | 273 ns | 447 ns |
| v4 cache-friendly | 31.9 M req/s | 81 ns | 115 ns | 205 ns | 398 ns |

v4 handles **2.8x** the throughput of v1 and cuts p99 latency by **46%**, with
identical behaviour (checked event-for-event by the differential test).
The far tail (p99.99, around 13-20 µs for every version) is the operating system
interrupting the process on a shared VM, not the engine.

To redraw the graph:

```bash
for i in 1 2 3 4 5; do ./build/obe_bench --csv results.csv; done
python tools/plot_latency.py results.csv docs/latency.svg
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
  detail/order_index.hpp  fixed-size open-addressing hash map (OrderId -> pool slot)
  net/protocol.hpp        binary wire protocol: fixed-size little-endian messages
  net/gateway.hpp         socket-free gateway: framing, id mapping, routing, market data
  net/socket.hpp          tiny portable TCP wrapper (Winsock / BSD sockets)
  sim/order_generator.hpp realistic random order stream + apply() helper
src/
  v1/order_book.cpp       v1 matching logic
  v2/order_book.cpp       v2 matching logic
  v3/order_book.cpp       v3 matching logic
  net/protocol.cpp        encode / decode
  net/gateway.cpp         gateway logic
  sim/order_generator.cpp generator implementation
tests/                    unit tests (run on every version), v2-only tests, v1-vs-v2 differential test
bench/                    latency/throughput benchmark
tools/plot_latency.py     draws docs/latency.svg from benchmark CSV (no dependencies)
apps/demo.cpp             readable demo that prints the ladder after each step
apps/live_view.cpp        live terminal view: top 10 levels, recent trades, stats
apps/gateway_server.cpp   TCP server: select() loop feeding the gateway
apps/gateway_client.cpp   test client: sends generated orders, measures round trips
docs/design.md            how and why it is built this way
```

## Roadmap

- [x] **v1**: `std::map` price levels, `std::list` queues, `unordered_map` index. Correct and readable; the reference for all later versions.
- [x] **v2**: price levels in a flat array indexed by tick (O(1) level lookup, best price tracked by index).
- [x] **v3**: preallocated order pool, intrusive lists and a fixed-size hash index: zero heap allocation after start-up (proved by a test that counts allocations).
- [x] **v4**: compact 32-byte orders, bitmap of non-empty levels, compile-time sides, listener as a template parameter.
- [x] Differential testing: every version replays the same streams and must produce exactly v1's events.
- [x] Latency graph comparing v1 to v4.
- [x] Live terminal view of the book (`obe_live`).
- [x] TCP gateway with a binary protocol, private execution reports, public market data, and cancel-on-disconnect (`obe_server`, `obe_client`).
- [ ] Optional: FPGA (Verilog) top-of-book / parser experiment.

See [docs/design.md](docs/design.md) for the design walk-through.
