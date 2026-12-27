// fpga_feed.cpp - writes the input of the FPGA simulation.
//
// Usage: obe_fpga_feed --in orders.csv --out changes.txt
//                      [--tick 5] [--stp off|newest|oldest|both]
//
// Runs the orders through the v4 book and writes every change of a price level,
// in order. fpga/sim/tb_replay.v reads the file. The first line is the lowest
// price and the tick size; every other line is one change:
//
//   ask add level qty last      level = (price - lowest price) / tick size
//   0 1 17 40 1                 40 more on the bids at level 17, end of request
//
// The hardware has 4096 levels per side. Real systems centre that window on
// yesterday's closing price; here it starts at the lowest price in the file.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>

#include "obe/sim/level_changes.hpp"
#include "obe/sim/order_csv.hpp"
#include "obe/v4/order_book.hpp"

namespace {

constexpr obe::Price kLevels = 4096;        // top_of_book.v: 2^(HI_W + LO_W)
constexpr obe::Qty   kMaxQty = UINT32_MAX;  // top_of_book.v: QTY_W = 32

[[noreturn]] void fail(const std::string& why) {
  std::fprintf(stderr, "%s\n", why.c_str());
  std::exit(1);
}

}  // namespace

int main(int argc, char** argv) {
  const char* const usage =
      "usage: obe_fpga_feed --in orders.csv --out changes.txt [--tick 5] [--stp off|newest|oldest|both]";
  std::string in_path, out_path;
  obe::Price  tick = 5;
  auto        stp = obe::StpPolicy::Off;
  for (int i = 1; i < argc; i += 2) {  // options come in pairs: name, value
    const std::string_view arg = argv[i];
    if (i + 1 == argc) fail(usage);
    const char* value = argv[i + 1];
    if (arg == "--in") in_path = value;
    else if (arg == "--out") out_path = value;
    else if (arg == "--tick") tick = std::strtoll(value, nullptr, 10);
    else if (arg == "--stp" && obe::parse_stp_policy(value)) stp = *obe::parse_stp_policy(value);
    else fail(usage);
  }
  if (in_path.empty() || out_path.empty() || tick <= 0) fail(usage);

  std::ifstream in(in_path);
  if (!in) fail("cannot open " + in_path);
  std::size_t bad_line = 0;
  const auto  commands = obe::sim::read_orders(in, bad_line);
  if (!commands) fail(in_path + ": line " + std::to_string(bad_line) + " is not a valid order");

  obe::sim::LevelChanges changes;
  obe::v4::BasicOrderBook<obe::sim::LevelChanges> book{changes, stp};
  for (const auto& c : *commands) {
    obe::sim::apply(book, c);
    changes.end_request(book);
  }
  if (changes.all().empty()) fail("these orders never change the book");

  const auto [low, high] =
      std::minmax_element(changes.all().begin(), changes.all().end(),
                          [](const auto& a, const auto& b) { return a.price < b.price; });
  const obe::Price lowest = low->price;
  if ((high->price - lowest) / tick >= kLevels) fail("prices are too far apart for the hardware's 4096 levels");

  std::ofstream out(out_path);
  out << lowest << ' ' << tick << '\n';
  for (const auto& c : changes.all()) {
    if ((c.price - lowest) % tick != 0) fail("price " + std::to_string(c.price) + " is not on the tick grid; set --tick");
    if (c.qty > kMaxQty) fail("a quantity does not fit the hardware's 32 bits");
    out << (c.side == obe::Side::Sell) << ' ' << c.add << ' ' << (c.price - lowest) / tick << ' ' << c.qty << ' '
        << c.last << '\n';
  }
  if (!out.flush()) fail("cannot write " + out_path);
  std::printf("%zu requests, %zu level changes, levels 0 to %lld\n", commands->size(), changes.all().size(),
              static_cast<long long>((high->price - lowest) / tick));
  return 0;
}
