// test_compact_index.cpp - v4's hash index checked against std::unordered_map.
#include <gtest/gtest.h>

#include <random>
#include <unordered_map>
#include <vector>

#include "obe/detail/compact_index.hpp"

namespace obe::detail {
namespace {

// A tiny table (32 entries for 16 orders) makes collisions, long probe runs
// and wrap-around at the end of the array happen constantly.
void compare_with_unordered_map(std::size_t max_orders, OrderId id_range, int steps) {
  std::vector<OrderId> pool(max_orders);  // slot -> id, like the book's order pool
  std::vector<std::uint32_t> free_slots;
  for (std::uint32_t s = 0; s < max_orders; ++s) free_slots.push_back(s);
  const auto key_of = [&](std::uint32_t s) { return pool[s]; };

  CompactIndex index(max_orders);
  std::unordered_map<OrderId, std::uint32_t> ref;
  std::mt19937_64 rng(5);
  for (int step = 0; step < steps; ++step) {
    const OrderId id = rng() % id_range;
    if (auto it = ref.find(id); it != ref.end()) {
      const std::uint32_t slot = it->second;
      index.erase(id, slot, key_of);
      pool[slot] = ~OrderId{0};  // a freed slot's id must never be looked at again
      free_slots.push_back(slot);
      ref.erase(it);
    } else if (!free_slots.empty()) {
      const std::uint32_t slot = free_slots.back();
      free_slots.pop_back();
      pool[slot] = id;
      index.insert(id, slot);
      ref[id] = slot;
    }
    ASSERT_EQ(index.size(), ref.size());
    for (const auto& [key, slot] : ref) ASSERT_EQ(index.find(key, key_of), slot) << "step " << step;
    const OrderId other = rng() % id_range;
    if (!ref.contains(other)) {
      ASSERT_EQ(index.find(other, key_of), CompactIndex::kNotFound);
    }
  }
}

TEST(CompactIndex, AgreesWithUnorderedMapWhenCrowded) { compare_with_unordered_map(16, 40, 50'000); }
TEST(CompactIndex, AgreesWithUnorderedMapOnSparseIds) { compare_with_unordered_map(64, 1'000'000'007, 20'000); }

}  // namespace
}  // namespace obe::detail
