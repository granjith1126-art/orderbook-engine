# Why v4 looked no faster than v1 on Windows

**Short answer:** Windows was running the benchmark in a power-saving mode that
halves its speed. With that switched off, v4 was already about 2.7x faster than
v1 on the laptop, as on Linux. The search also turned up a real problem, a hash
index too big for the laptop's cache. Fixing both gives 3.8x.

## The symptom

| Machine | v1 | v4 | v4 / v1 |
|---|---|---|---|
| Cloud VM, Linux, GCC | 11.2 M req/s | 31.9 M req/s | 2.8x |
| Laptop, Windows, Visual Studio | 11.6 M req/s | 12.2 M req/s | 1.05x |

The laptop has an AMD Ryzen 5 7520U: 512 KB of L2 cache per core and 4 MB of L3.

## Cause 1: Windows slowed the process down

Windows can run a background process in a power-saving mode called EcoQoS, at a
lower clock speed. A program can opt out with `SetProcessInformation`. The
original, unchanged benchmark was run in three modes, taking turns. Medians of 3
runs, in million requests per second:

| Mode | v1 | v2 | v3 | v4 | v4 / v1 |
|---|---|---|---|---|---|
| Started normally in the background | 6.4 | 7.7 | 14.1 | 16.3 | 2.5x |
| Power saving forced on | 6.3 | 7.5 | 13.4 | 16.0 | 2.5x |
| Power saving switched off | 11.9 | 13.9 | 24.0 | 32.1 | 2.7x |

"Normal" matches "forced on", so Windows was throttling it. Pinning the process
to a core and raising its priority did not prevent this.

The first result fits throttling that began partway through: v1 ran first and got
11.6, which is full speed, while v4 ran last and got 12.2, close to its throttled
speed. That part is an inference. The original run was not recorded in enough
detail to prove it, and 12.2 is a little below the throttled runs measured later
(14 to 17).

**Fixes in `obe_bench`:** it opts out of EcoQoS, the versions take turns instead
of always running in the same order, and it reports the median and range of
several runs. A slowdown now affects every version, and shows up in the range.

## Cause 2: a hash index too big for the cache

The laptop's L2 cache is a quarter of the size of the cloud VM's (2 MB), so cache
use was the other suspect. The benchmark keeps about 2,300 orders in the book,
but the id index was a 2 MB table: 131,072 entries of 16 bytes. Hashing scatters
ids over the whole table on purpose, so even a nearly empty table is touched
everywhere, and lookups keep missing the L2 cache.

Shrinking only `max_orders` tests this, since nothing else changes. v4 with the
original index, in a Linux VM on the same laptop:

| `max_orders` | Index size | v4 throughput |
|---|---|---|
| 65,536 | 2 MB | 28.9 M req/s |
| 32,768 | 1 MB | 48.9 M req/s |
| 16,384 | 512 KB | 52.5 M req/s |

A smaller limit would hide the problem but also shrink the book. Instead, v4 now
uses `detail::CompactIndex`, which stores only the 4-byte slot number and reads
the id from the order itself. The same 65,536 orders need a 512 KB table.

Old and new index compared in one program, at 65,536 orders:

| Machine | 16-byte entries | 4-byte entries | Gain |
|---|---|---|---|
| Laptop, Linux VM, GCC | 31.4 M req/s | 56.0 M req/s | +78% |
| Laptop, Windows, Visual Studio (throttled) | 17.6 M req/s | 23.3 M req/s | +32% |
| Cloud VM, Linux, GCC | 37.0 M req/s | 45.9 M req/s | +24% |

The Windows row was measured before the throttling was understood, so its
absolute numbers are low; both columns were throttled alike.

## What was ruled out

* **Compiler flags.** `/Ob3 /GL /arch:AVX2` made no clear difference.
* **Compiler.** A GCC build of the same source, run on Windows, was 15% to 30%
  faster than Visual Studio's, but for every version, so it does not explain a
  missing v4 gain.

Two measurement flaws were fixed along the way. `steady_clock` ticks every 100 ns
on Windows, too coarse for a 60 ns request, so latency now uses the CPU's
time-stamp counter. And the random order stream differed between standard
libraries, so the two machines were not running the same orders; now they are.

## Result

| Laptop, Windows, Visual Studio | v1 | v4 | v4 / v1 |
|---|---|---|---|
| First run | 11.6 M req/s | 12.2 M req/s | 1.05x |
| Now | 11.9 M req/s | 44.9 M req/s | 3.8x |

**Lessons:** measure the versions in turns, not one after another. Check what the
operating system is doing before blaming the code. And a data structure's
size matters even when it is almost empty.
