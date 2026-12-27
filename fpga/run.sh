#!/usr/bin/env bash
# Simulates the FPGA module: random tests against a model, then the same orders
# through the C++ engine and through the hardware, which must report the same best
# bid and ask after every request.
#
#   fpga/run.sh [directory of the C++ programs, default build]
#
# Needs Icarus Verilog (Ubuntu: apt install iverilog).
set -euo pipefail
cd "$(dirname "$0")/.."
bin=${1:-build}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

iverilog -g2005 -o "$tmp/random" fpga/rtl/*.v fpga/sim/tb_random.v
iverilog -g2005 -o "$tmp/replay" fpga/rtl/*.v fpga/sim/tb_replay.v

# The expected answers come from v1, the simplest book; the level changes that
# feed the hardware come from v4.
compare() {  # name, self-trade prevention, options for generating the orders
  local name=$1 stp=$2 dir
  shift 2
  dir=$(mktemp -d "$tmp/XXXXXX")
  "$bin/obe_replay" "$@" --stp "$stp" --book v1 --save-orders "$dir/orders.csv" --market-data "$dir/feed.csv" > /dev/null
  "$bin/obe_fpga_feed" --in "$dir/orders.csv" --stp "$stp" --out "$dir/changes.txt" > /dev/null
  vvp -n "$tmp/replay" "+in=$dir/changes.txt" "+out=$dir/hardware.csv"
  grep ',TOP,' "$dir/feed.csv" | cut -d, -f6-9 > "$dir/engine.csv"
  cmp "$dir/engine.csv" "$dir/hardware.csv"
  echo "PASS: $name: $(wc -l < "$dir/engine.csv") best bid/ask updates are the same as the C++ engine's"
}

# Simulation is slow and each run uses one core, so they run side by side.
jobs=()
for seed in 1 2 3; do
  vvp -n "$tmp/random" +seed=$seed & jobs+=($!)
done
compare "plain orders" off --orders 100000 --seed 42 & jobs+=($!)
compare "all order types" both --orders 100000 --seed 7 --advanced 1 & jobs+=($!)

failed=0
for job in "${jobs[@]}"; do wait "$job" || failed=1; done
[ "$failed" = 0 ] && echo "all passed" || { echo "FAILED"; exit 1; }
