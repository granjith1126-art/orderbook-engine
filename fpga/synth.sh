#!/usr/bin/env bash
# Builds the module for a real chip, a Lattice ECP5-85, with open-source tools and
# reports its size and highest clock frequency. No board is needed.
#
# Needs Yosys and nextpnr (Ubuntu: apt install yosys nextpnr-ecp5).
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

yosys -q -p "read_verilog fpga/rtl/top_of_book.v fpga/rtl/msb_index.v
             synth_ecp5 -top top_of_book -json $tmp/netlist.json"

# Placement starts from a random arrangement, so try two.
for seed in 1 2; do
  nextpnr-ecp5 --85k --speed 8 --package CABGA756 --freq 200 --timing-allow-fail --seed $seed \
               --json "$tmp/netlist.json" > "$tmp/log" 2>&1 || { tail -20 "$tmp/log"; exit 1; }
  [ $seed = 1 ] && grep -E '^Info:[[:space:]]+(TRELLIS_COMB|TRELLIS_FF|DP16KD):' "$tmp/log"
  echo "seed $seed: $(grep 'Max frequency' "$tmp/log" | tail -1 | grep -oE '[0-9.]+ MHz' | head -1)"
done
