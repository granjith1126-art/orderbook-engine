// test_order_generator.cpp - checks the traffic generator itself.
#include <gtest/gtest.h>

#include <unordered_set>

#include "obe/sim/order_generator.hpp"

namespace obe::sim {
namespace {

TEST(OrderGenerator, SameSeedGivesSameStream) {
  auto a = OrderGenerator({.seed = 1}).generate(10'000);
  auto b = OrderGenerator({.seed = 1}).generate(10'000);
  ASSERT_EQ(a.size(), b.size());
  for (std::size_t i = 0; i < a.size(); ++i) {
    EXPECT_EQ(a[i].type, b[i].type);
    EXPECT_EQ(a[i].id, b[i].id);
    EXPECT_EQ(a[i].price, b[i].price);
    EXPECT_EQ(a[i].qty, b[i].qty);
  }
}

TEST(OrderGenerator, ProducesValidMixOfRequests) {
  const auto cmds = OrderGenerator({.seed = 3}).generate(100'000);
  std::size_t counts[4] = {};
  std::unordered_set<OrderId> new_ids;
  for (const auto& c : cmds) {
    ++counts[static_cast<int>(c.type)];
    if (c.type == CommandType::AddLimit || c.type == CommandType::AddMarket) {
      EXPECT_GT(c.qty, 0);
      EXPECT_TRUE(new_ids.insert(c.id).second) << "new order ids must be unique";
    }
    if (c.type == CommandType::AddLimit || c.type == CommandType::Modify) {
      EXPECT_GT(c.price, 0);
      EXPECT_GT(c.qty, 0);
      EXPECT_EQ(c.price % 5, 0) << "prices must be on the tick grid";
    }
  }
  // Every request type shows up in a meaningful share.
  for (std::size_t n : counts) {
    EXPECT_GT(n, 2'000u);
  }
}

}  // namespace
}  // namespace obe::sim
