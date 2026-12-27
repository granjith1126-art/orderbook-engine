// test_differential.cpp - "differential testing": feed the exact same random
// stream to v1 (the simple reference) and a faster version, and require
// that they report exactly the same events, in the same order.
//
// v1 is easy to trust because it is simple. If a faster version disagrees on
// a single trade, price or quantity, this test fails and prints where.
// Every new version gets one line at the bottom of this file.
#include <gtest/gtest.h>

#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

#include "obe/sim/order_generator.hpp"
#include "obe/v1/order_book.hpp"
#include "obe/v2/order_book.hpp"
#include "obe/v3/order_book.hpp"
#include "obe/v4/order_book.hpp"

namespace obe {
namespace {

// Turns every event into one line of text, so two logs can be compared
// with a plain ==.
class LogListener final : public EventListener {
 public:
  void on_order_rested(OrderId id, Side s, Price p, Qty q) override { add("REST", id, int(s), p, q); }
  void on_modified(OrderId id, Price p, Qty q) override { add("MOD", id, 0, p, q); }
  void on_trade(const Trade& t) override {
    add("TRADE", t.taker_id, int(t.taker_side), t.price, t.qty, t.maker_id);
  }
  void on_cancelled(OrderId id, Qty q) override { add("CXL", id, 0, 0, q); }
  void on_rejected(OrderId id, RejectReason r) override { add("REJ", id, int(r), 0, 0); }
  void on_top_of_book(const TopOfBook& b) override {
    add("TOB", 0, 0, b.bid_price, b.bid_qty, static_cast<std::uint64_t>(b.ask_price),
        static_cast<std::uint64_t>(b.ask_qty));
  }

  void on_self_trade_prevented(OrderId t, OrderId m, Price p) override { add("STP", t, 0, p, 0, m); }
  void on_iceberg_refreshed(OrderId id, Side s, Price p, Qty v, Qty h) override {
    add("ICE", id, int(s), p, v, static_cast<std::uint64_t>(h));
  }
  void on_stop_accepted(OrderId id, Side s, Price p, Qty q) override { add("STOP", id, int(s), p, q); }
  void on_stop_triggered(OrderId id) override { add("TRIG", id, 0, 0, 0); }

  std::vector<std::string> lines;

 private:
  void add(const char* kind, std::uint64_t a, int b, std::int64_t c, std::int64_t d, std::uint64_t e = 0,
           std::uint64_t f = 0) {
    std::ostringstream os;
    os << kind << ' ' << a << ' ' << b << ' ' << c << ' ' << d << ' ' << e << ' ' << f;
    lines.push_back(os.str());
  }
};

template <class Book, class... Options>
std::vector<std::string> replay(const std::vector<sim::Command>& cmds, std::vector<std::size_t>* sizes,
                                Options... options) {
  LogListener log;
  Book book{log, options...};
  for (const auto& c : cmds) {
    sim::apply(book, c);
    sizes->push_back(book.order_count());
  }
  return log.lines;
}

// Compares `Book` against v1 on three different random streams. `options` are
// extra constructor arguments for both books.
template <class Book, class... Options>
void expect_same_as_v1(sim::GeneratorConfig config = {}, Options... options) {
  for (std::uint64_t seed : {1u, 2u, 3u}) {
    config.seed = seed;
    const auto cmds = sim::OrderGenerator(config).generate(100'000);
    std::vector<std::size_t> sizes1, sizes2;
    const auto log1 = replay<v1::OrderBook>(cmds, &sizes1, options...);
    const auto log2 = replay<Book>(cmds, &sizes2, options...);

    ASSERT_EQ(sizes1, sizes2) << "order counts diverged, seed " << seed;
    ASSERT_EQ(log1.size(), log2.size()) << "different number of events, seed " << seed;
    for (std::size_t i = 0; i < log1.size(); ++i) {
      ASSERT_EQ(log1[i], log2[i]) << "first difference at event " << i << ", seed " << seed;
    }
    EXPECT_GT(log1.size(), cmds.size());  // sanity: plenty of events were compared
  }
}

TEST(Differential, V2MatchesV1EventForEvent) { expect_same_as_v1<v2::OrderBook>(); }
TEST(Differential, V3MatchesV1EventForEvent) { expect_same_as_v1<v3::OrderBook>(); }
TEST(Differential, V4MatchesV1EventForEvent) { expect_same_as_v1<v4::OrderBook>(); }
// v4 with the listener type known at compile time (the fast path).
TEST(Differential, V4TemplatedListenerMatchesV1) { expect_same_as_v1<v4::BasicOrderBook<LogListener>>(); }

// Self-trade prevention, iceberg and stop orders, under every policy.
class DifferentialAdvanced : public ::testing::TestWithParam<StpPolicy> {};
TEST_P(DifferentialAdvanced, V4MatchesV1) {
  expect_same_as_v1<v4::OrderBook>({.owners = 5, .p_iceberg = 0.2, .p_stop = 0.1}, GetParam());
}
INSTANTIATE_TEST_SUITE_P(Policies, DifferentialAdvanced,
                         ::testing::Values(StpPolicy::Off, StpPolicy::CancelNewest, StpPolicy::CancelOldest,
                                           StpPolicy::CancelBoth),
                         [](const auto& param) { return std::string(to_string(param.param)); });

}  // namespace
}  // namespace obe
