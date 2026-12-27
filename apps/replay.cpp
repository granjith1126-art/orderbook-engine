// replay.cpp - generate or load a stream of orders, run it through the
// engine, and save the orders and/or the resulting market data as CSV.
//
// Usage:
//   obe_replay [--orders N] [--seed S]     generate N random requests, or
//   obe_replay --in orders.csv             read them from a file
//              [--save-orders FILE]        write the requests
//              [--market-data FILE]        write trades and best bid/ask changes
//              [--book v1|v4]              which engine to use (default v4)
//              [--stp off|newest|oldest|both]  self-trade prevention (default off)
//              [--advanced 1]              generate owners, iceberg and stop orders too
//
// The same input always gives the same output, byte for byte, whichever book
// is used.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "obe/market_data_csv.hpp"
#include "obe/sim/order_csv.hpp"
#include "obe/v1/order_book.hpp"
#include "obe/v4/order_book.hpp"

namespace {

template <class Book>
void replay(const std::vector<obe::sim::Command>& cmds, std::ostream& market_data, obe::StpPolicy stp) {
  obe::MarketDataCsv feed{market_data};
  Book book{feed, stp};
  std::size_t accepted = 0;
  for (const auto& c : cmds) accepted += obe::sim::apply(book, c);

  std::printf("requests: %zu (%zu accepted, %zu rejected)\n", cmds.size(), accepted, cmds.size() - accepted);
  std::printf("trades: %llu, volume %lld\n", static_cast<unsigned long long>(feed.trades()),
              static_cast<long long>(feed.volume()));
  std::printf("market-data messages: %llu\n", static_cast<unsigned long long>(feed.messages()));
  const obe::TopOfBook top = book.top_of_book();
  std::printf("final book: %zu orders, %zu waiting stops, bid %lld @ %lld, ask %lld @ %lld\n", book.order_count(), book.stop_count(),
              static_cast<long long>(top.bid_qty), static_cast<long long>(top.bid_price),
              static_cast<long long>(top.ask_qty), static_cast<long long>(top.ask_price));
}

[[noreturn]] void fail(const std::string& why) {
  std::fprintf(stderr, "%s\n", why.c_str());
  std::exit(1);
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t   orders = 100'000;
  std::uint64_t seed   = 42;
  bool          advanced = false;
  std::string   stp_name = "off";
  std::string   in_path, orders_path, market_data_path, book = "v4";
  for (int i = 1; i < argc; i += 2) {  // options come in pairs: name, value
    const std::string_view arg = argv[i];
    const char* value = (i + 1 < argc) ? argv[i + 1] : nullptr;
    if (value && arg == "--orders") orders = std::strtoull(value, nullptr, 10);
    else if (value && arg == "--seed") seed = std::strtoull(value, nullptr, 10);
    else if (value && arg == "--in") in_path = value;
    else if (value && arg == "--save-orders") orders_path = value;
    else if (value && arg == "--market-data") market_data_path = value;
    else if (value && arg == "--book") book = value;
    else if (value && arg == "--stp") stp_name = value;
    else if (value && arg == "--advanced") advanced = std::string_view(value) != "0";
    else fail("usage: obe_replay [--orders N] [--seed S] [--in FILE] [--save-orders FILE]\n"
              "                  [--market-data FILE] [--book v1|v4]\n"
              "                  [--stp off|newest|oldest|both] [--advanced 1]");
  }
  if (book != "v1" && book != "v4") fail("--book must be v1 or v4");

  const auto stp = obe::parse_stp_policy(stp_name);
  if (!stp) fail("--stp must be off, newest, oldest or both");

  std::vector<obe::sim::Command> cmds;
  if (in_path.empty()) {
    obe::sim::GeneratorConfig config{.seed = seed};
    if (advanced) {
      config.owners = 20;
      config.p_iceberg = 0.1;
      config.p_stop = 0.1;
    }
    cmds = obe::sim::OrderGenerator(config).generate(orders);
  } else {
    std::ifstream in(in_path);
    if (!in) fail("cannot open " + in_path);
    std::size_t bad_line = 0;
    auto loaded = obe::sim::read_orders(in, bad_line);
    if (!loaded) fail(in_path + ": line " + std::to_string(bad_line) + " is not a valid order");
    cmds = std::move(*loaded);
  }

  if (!orders_path.empty()) {
    std::ofstream out(orders_path);
    obe::sim::write_orders(out, cmds);
    if (!out.flush()) fail("cannot write " + orders_path);
  }

  std::ofstream market_data;  // stays closed, discarding output, unless a file was asked for
  if (!market_data_path.empty()) {
    market_data.open(market_data_path);
    if (!market_data) fail("cannot write " + market_data_path);
  }
  if (book == "v1") replay<obe::v1::OrderBook>(cmds, market_data, *stp);
  else replay<obe::v4::BasicOrderBook<obe::MarketDataCsv>>(cmds, market_data, *stp);
  if (!market_data_path.empty() && !market_data.flush()) fail("cannot write " + market_data_path);
  return 0;
}
