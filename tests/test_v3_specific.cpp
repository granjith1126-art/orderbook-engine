// test_v3_specific.cpp - the fixed-size pieces of v3: the order pool limit
// and the open-addressing hash map.
#include <gtest/gtest.h>

#include <random>
#include <unordered_map>

#include "obe/detail/order_index.hpp"
#include "obe/v3/order_book.hpp"
#include "recording_listener.hpp"

namespace obe {
namespace {

TEST(V3OrderBook, RejectsWhenPoolIsFullAndRecoversAfterCancel) {
  test::RecordingListener events;
  v3::OrderBook book{events, v3::Config{.max_orders = 3}};
  EXPECT_TRUE(book.add_limit(1, Side::Buy, 100, 1));
  EXPECT_TRUE(book.add_limit(2, Side::Buy, 101, 1));
  EXPECT_TRUE(book.add_limit(3, Side::Buy, 102, 1));
  EXPECT_FALSE(book.add_limit(4, Side::Buy, 103, 1));
  ASSERT_EQ(events.rejected.size(), 1u);
  EXPECT_EQ(events.rejected[0].reason, RejectReason::BookFull);

  // Market orders never rest, so they still work when the pool is full.
  EXPECT_TRUE(book.add_market(5, Side::Sell, 1));
  EXPECT_EQ(book.order_count(), 2u);

  // Slots are reused after orders leave.
  EXPECT_TRUE(book.cancel(1));
  EXPECT_TRUE(book.add_limit(6, Side::Buy, 99, 1));
  EXPECT_TRUE(book.add_limit(7, Side::Buy, 98, 1));
  EXPECT_EQ(book.order_count(), 3u);
  EXPECT_EQ(book.best_bid(), 101);

  // A modify that loses priority frees its slot first, so it always fits.
  EXPECT_TRUE(book.modify(7, 104, 1));
  EXPECT_EQ(book.best_bid(), 104);
}

TEST(OrderIndex, MatchesUnorderedMapUnderRandomInsertsAndErases) {
  detail::OrderIndex index(1000);
  std::unordered_map<OrderId, std::uint32_t> reference;
  std::mt19937_64 rng(5);
  std::uniform_int_distribution<OrderId> any_id(0, 3000);  // small range => many collisions

  for (int step = 0; step < 200'000; ++step) {
    const OrderId id = any_id(rng);
    if (reference.contains(id)) {
      index.erase(id);
      reference.erase(id);
    } else if (reference.size() < 1000) {
      const auto v = static_cast<std::uint32_t>(step);
      index.insert(id, v);
      reference[id] = v;
    }
    // Spot-check a few ids every step.
    for (int k = 0; k < 3; ++k) {
      const OrderId probe = any_id(rng);
      auto it = reference.find(probe);
      const std::uint32_t expected = (it == reference.end()) ? detail::OrderIndex::kNotFound : it->second;
      ASSERT_EQ(index.find(probe), expected) << "step " << step << " id " << probe;
    }
    ASSERT_EQ(index.size(), reference.size());
  }
}

TEST(OrderIndex, EraseMissingIdIsHarmless) {
  detail::OrderIndex index(8);
  index.insert(1, 10);
  index.erase(2);
  EXPECT_EQ(index.find(1), 10u);
  EXPECT_EQ(index.size(), 1u);
}

}  // namespace
}  // namespace obe
