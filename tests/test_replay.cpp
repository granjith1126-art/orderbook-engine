// test_replay.cpp - order files, the market-data feed, and reproducibility.
#include <gtest/gtest.h>

#include <sstream>

#include "obe/market_data_csv.hpp"
#include "obe/sim/order_csv.hpp"
#include "obe/v1/order_book.hpp"
#include "obe/v4/order_book.hpp"

namespace obe {
namespace {

template <class Book>
std::string market_data(const std::vector<sim::Command>& cmds) {
  std::ostringstream out;
  MarketDataCsv feed{out};
  Book book{feed};
  for (const auto& c : cmds) sim::apply(book, c);
  return out.str();
}

TEST(Replay, OrdersSurviveARoundTripThroughCsv) {
  const auto cmds = sim::OrderGenerator({.seed = 5, .owners = 3, .p_iceberg = 0.2, .p_stop = 0.1}).generate(20'000);
  std::stringstream file;
  sim::write_orders(file, cmds);
  std::size_t bad_line = 0;
  const auto loaded = sim::read_orders(file, bad_line);
  ASSERT_TRUE(loaded);
  ASSERT_EQ(loaded->size(), cmds.size());
  for (std::size_t i = 0; i < cmds.size(); ++i) {
    ASSERT_EQ(sim::to_csv((*loaded)[i]), sim::to_csv(cmds[i]));
    ASSERT_EQ((*loaded)[i].extra, cmds[i].extra);
    ASSERT_EQ((*loaded)[i].owner, cmds[i].owner);
  }
}

TEST(Replay, BadLinesAreReportedByNumber) {
  for (const char* bad : {"LIMIT,1,BUY,100", "LIMIT,1,BUY,100,5,6", "LIMIT,1,BUY,100,5x", "LIMIT,,BUY,100,5",
                          "HELLO,1,BUY,100,5", "LIMIT,1,HOLD,100,5", "LIMIT,-1,BUY,100,5",
                          "LIMIT,1,BUY,100,5,0,70000", "ICEBERG,1,BUY,100,5,2,1,1"}) {
    std::istringstream file(std::string("type,id,side,price,qty\r\nCANCEL,1,BUY,0,0\r\n\n") + bad + "\n");
    std::size_t bad_line = 0;
    EXPECT_FALSE(sim::read_orders(file, bad_line)) << bad;
    EXPECT_EQ(bad_line, 4u) << bad;
  }
}

TEST(Replay, MarketDataFeedFormat) {
  const std::vector<sim::Command> cmds = {
      {sim::CommandType::AddLimit, Side::Buy, kNoOwner, 1, 100, 40},
      {sim::CommandType::AddMarket, Side::Sell, kNoOwner, 2, 0, 10},
  };
  EXPECT_EQ(market_data<v4::OrderBook>(cmds),
            "seq,event,side,price,qty,bid_price,bid_qty,ask_price,ask_qty\n"
            "1,TOP,,,,100,40,0,0\n"
            "2,TRADE,SELL,100,10,,,,\n"
            "3,TOP,,,,100,30,0,0\n");
}

TEST(Replay, V1AndV4PublishTheSameFeed) {
  const auto cmds = sim::OrderGenerator({.seed = 6}).generate(50'000);
  EXPECT_EQ(market_data<v1::OrderBook>(cmds), market_data<v4::BasicOrderBook<MarketDataCsv>>(cmds));
}

// The generator promises the same stream on every platform. CI runs this on
// GCC, Clang and MSVC, so a platform that differs fails here.
TEST(Replay, GeneratorStreamIsTheSameOnEveryPlatform) {
  std::uint64_t hash = 0xcbf29ce484222325ull;  // FNV-1a
  for (const auto& c : sim::OrderGenerator({.seed = 42}).generate(100'000)) {
    for (const char ch : sim::to_csv(c)) hash = (hash ^ static_cast<unsigned char>(ch)) * 0x100000001b3ull;
  }
  EXPECT_EQ(hash, 13049701813828955535ull);
}

}  // namespace
}  // namespace obe
