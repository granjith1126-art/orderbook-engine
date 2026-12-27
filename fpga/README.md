# Top of book on an FPGA

A Verilog module that keeps the best bid and best ask of one instrument. It takes
changes to price levels, "add 40 to the bids at level 17", and reports the best
prices and quantities after every request.

* **One change per clock cycle, always.** No stalls, even when consecutive changes
  hit the same level.
* **Always 13 cycles.** The answer comes exactly 13 clock cycles after the last
  change of a request, whatever the book looks like.
* **Checked against the C++ engine.** On 200,000 random requests, including iceberg
  and stop orders and self-trade prevention, all 43,712 updates of the best bid and
  ask are identical to those of the v1 book.
* **145 MHz** on a Lattice ECP5-85 according to the open-source place-and-route
  tools: 145 million changes per second, 90 ns per answer. It has been simulated
  and placed, not run on a board.

| ECP5-85 resource | used | share |
|---|---|---|
| logic cells | 3,596 | 4% |
| flip-flops | 1,354 | 1% |
| block RAMs | 32 | 15% |

## Why build this in hardware?

The C++ book answers in about 49 ns at the median, but its slowest 1 in 1000
requests take over 260 ns: a cache miss, a mispredicted branch, an interrupt. This
circuit has none of those. Its latency is one number, not a distribution. It also
sits where the data arrives: a CPU first has to get the packet through the network
stack or at least across PCIe.

The two are not doing the same job, though. The C++ engine matches orders and
looks up order ids. This module is the *receiving* side, what a trading firm runs
to follow an exchange's feed. It expects price levels, so a complete feed handler
would need a network decoder and an order-id table in front of it.

## How it works

```
              1    2      3        4         5        6        7       8       9   10    11      12
 change ──> read old ─> add or ─> set or ─> update ─> best ─> read ─> best ─> read its ─> best ─> publish
            quantity    take      clear     summary   word    word    level   quantity    bid,    at end of
            (qty_a)     away      leaf bit                    (leaf_b) in it  (qty_b)     ask     request
               ^          │ ^        │
               └──────────┴─┴────────┘ write back; newer results are forwarded
```

It is the v4 book's idea in hardware: an array of quantities indexed by price
level, plus a bitmap of non-empty levels. The bitmap has two layers of 64 bits, so
the best of 4096 levels is found with two small priority encoders.

Four problems that software does not have:

* **Changes overlap.** When a change reads its level's quantity, the three before
  it have not written theirs yet. If one was for the same level, its result is
  *forwarded* straight from the pipeline.
* **Later changes must stay invisible.** The search for the best level takes
  several cycles, while newer changes keep arriving. So the memories that are read
  late have a second copy, which every change updates only when it gets to that
  stage. Each stage then sees the book exactly as its own change left it.
* **Best means opposite things.** The best bid is the highest price, the best ask
  the lowest. Ask level numbers are inverted on the way in, so one search circuit
  serves both sides.
* **Memory can't be cleared at once.** After reset the module spends 8192 cycles
  writing zeros and holds `ready` low.

Timing set the final structure. The first version reached 105 MHz: finding the
highest 1 by halving the word six times was one long chain of logic. Searching
eight groups at the same time moved the slowest path to the forwarding, and
comparing addresses one stage early brought it to 145 MHz.

## Ports

| Port | Meaning |
|---|---|
| `ready` | low while the memories are cleared after `rst`; inputs are ignored |
| `in_valid`, `in_ask`, `in_add`, `in_level`, `in_qty` | one change: side, add or take away, level number, quantity |
| `in_last` | last change of a request; one that trades and rests changes several levels |
| `out_valid`, `out_changed` | an answer, and whether it differs from the previous one |
| `bid_level`, `bid_qty`, `ask_level`, `ask_qty` | the best prices; quantity 0 = that side is empty |
| `error` | a level went below 0 or overflowed; stays high until reset |

Level = (price − lowest price) / tick size. 4096 levels of 5 paise cover Rs 204.80.

## Run it

```bash
sudo apt install iverilog              # simulation
cmake -S . -B build && cmake --build build -j
fpga/run.sh                            # all tests, about half a minute

sudo apt install yosys nextpnr-ecp5    # optional: size and clock speed
fpga/synth.sh
```

On Windows, use WSL.

## How it is tested

* `sim/tb_random.v` sends 300,000 random changes per seed and compares every answer,
  and the cycle it arrives in, with a simple model that loops over all levels. The
  book is only 32 levels, so changes to the same level constantly meet in the
  pipeline. It also resets the module mid-stream.
* `sim/tb_replay.v` runs the changes of a real engine run through the full-size module.
  `obe_fpga_feed` writes them from the v4 book and `run.sh` compares the result with
  the market data of the v1 book, line by line.
* To check the tests themselves, nine bugs were put in one at a time, such as
  leaving out one forwarding path. The random test found all nine.
