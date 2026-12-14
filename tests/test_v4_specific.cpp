// test_v4_specific.cpp - the bitmap used by v4 to find the next price level.
#include <gtest/gtest.h>

#include <random>
#include <set>

#include "obe/v4/order_book.hpp"
#include "recording_listener.hpp"

namespace obe::v4 {
namespace {

TEST(LevelBitmap, FindsNeighboursAcrossWordBoundaries) {
  LevelBitmap bits(300);
  EXPECT_EQ(bits.next_at_or_above(0), LevelBitmap::kNone);
  EXPECT_EQ(bits.prev_at_or_below(299), LevelBitmap::kNone);

  bits.set(5);
  bits.set(63);
  bits.set(64);
  bits.set(250);
  EXPECT_EQ(bits.next_at_or_above(0), 5);
  EXPECT_EQ(bits.next_at_or_above(6), 63);
  EXPECT_EQ(bits.next_at_or_above(64), 64);
  EXPECT_EQ(bits.next_at_or_above(65), 250);
  EXPECT_EQ(bits.next_at_or_above(251), LevelBitmap::kNone);
  EXPECT_EQ(bits.prev_at_or_below(299), 250);
  EXPECT_EQ(bits.prev_at_or_below(249), 64);
  EXPECT_EQ(bits.prev_at_or_below(63), 63);
  EXPECT_EQ(bits.prev_at_or_below(62), 5);
  EXPECT_EQ(bits.prev_at_or_below(4), LevelBitmap::kNone);
  bits.clear(63);
  EXPECT_EQ(bits.next_at_or_above(6), 64);
}

TEST(LevelBitmap, AgreesWithStdSetOnRandomOperations) {
  constexpr std::size_t kBits = 5000;
  LevelBitmap bits(kBits);
  std::set<std::size_t> ref;
  std::mt19937 rng(9);
  std::uniform_int_distribution<std::size_t> any(0, kBits - 1);
  for (int step = 0; step < 50'000; ++step) {
    const std::size_t i = any(rng);
    if (ref.contains(i)) { bits.clear(i); ref.erase(i); } else { bits.set(i); ref.insert(i); }

    const std::size_t q = any(rng);
    auto up = ref.lower_bound(q);
    ASSERT_EQ(bits.next_at_or_above(q), up == ref.end() ? LevelBitmap::kNone : std::ptrdiff_t(*up));
    auto down = ref.upper_bound(q);
    ASSERT_EQ(bits.prev_at_or_below(q), down == ref.begin() ? LevelBitmap::kNone : std::ptrdiff_t(*std::prev(down)));
  }
}

TEST(V4OrderBook, WorksWithConcreteListenerType) {
  test::RecordingListener events;
  BasicOrderBook<test::RecordingListener> book{events};
  book.add_limit(1, Side::Sell, 120, 5);
  book.add_limit(2, Side::Sell, 1000, 5);  // far away: bitmap must find it
  book.add_market(3, Side::Buy, 7);
  ASSERT_EQ(events.trades.size(), 2u);
  EXPECT_EQ(events.trades[1].price, 1000);
  EXPECT_EQ(book.volume_at(Side::Sell, 1000), 3);
  EXPECT_EQ(book.best_ask(), 1000);
}

}  // namespace
}  // namespace obe::v4
