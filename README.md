# orderbook-engine

A limit order book and matching engine written in C++20, built step by step
from a simple, obviously-correct version towards a low-latency one, with tests
and benchmarks at every step.

> Status: **phase 1 (v1) complete**: correct matching engine, unit tests,
> realistic order generator, latency benchmark, demo. Optimised versions are
> next (see [Roadmap](#roadmap)).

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
```

**Windows with Visual Studio 2022 (Developer PowerShell)**

```powershell
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
.\build\Release\obe_demo.exe
.\build\Release\obe_bench.exe
```

Benchmark options: `--orders N` (default 1,000,000), `--warmup N`, `--seed S`,
and `--csv results.csv` to append a summary row (used later for the latency
graph comparing versions). Sanitizer build: add `-DOBE_SANITIZE=ON`.

## Benchmark (v1)

1,000,000 requests after 200,000 warm-up requests; mix of 45% limit, 5% market,
40% cancel, 10% modify; about 2,600 orders resting in the book. Numbers include
~28 ns of clock-reading overhead. Measured on a shared 4-core cloud VM (GCC 13,
`-O3`), so expect some noise; run it on your own machine for real numbers.

| | throughput | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| v1 `std::map` | 13.3 M req/s | 96 ns | 180 ns | 301 ns | 501 ns |

The far tail (p99.99 around 17 µs) is mostly memory allocation and the
operating system interrupting the process; removing that is exactly what v3
and v4 are for.

## Project layout

```
include/obe/
  types.hpp               Price, Qty, OrderId, Side, RejectReason
  events.hpp              Trade, TopOfBook, EventListener (what the book reports)
  order_book_concept.hpp  C++20 concept: the API every book version must have
  v1/order_book.hpp       v1 book: std::map price levels + std::list FIFO queues
  sim/order_generator.hpp realistic random order stream + apply() helper
src/
  v1/order_book.cpp       v1 matching logic
  sim/order_generator.cpp generator implementation
tests/                    GoogleTest unit tests + randomised invariant test
bench/                    latency/throughput benchmark
apps/demo.cpp             readable demo that prints the ladder after each step
docs/design.md            how and why it is built this way
```

## Roadmap

- [x] **v1**: `std::map` price levels, `std::list` queues, `unordered_map` index. Correct and readable; the reference for all later versions.
- [ ] **v2**: price levels in a flat array indexed by tick (O(1) best-price and level lookup).
- [ ] **v3**: preallocated order pool and intrusive lists: zero heap allocation on the hot path.
- [ ] **v4**: cache-friendly layout (struct-of-arrays, compact orders), listener as a template parameter.
- [ ] Differential testing: every version replays the same streams and must produce exactly v1's events.
- [ ] Latency graph comparing v1 to v4.
- [ ] Live terminal view of the book.
- [ ] TCP gateway with a binary protocol, and a market-data publisher.
- [ ] Optional: FPGA (Verilog) top-of-book / parser experiment.

See [docs/design.md](docs/design.md) for the design walk-through.
