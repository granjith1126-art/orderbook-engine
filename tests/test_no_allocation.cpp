// test_no_allocation.cpp - proves v3's main promise: after construction,
// processing orders performs ZERO heap allocations.
//
// How: this file replaces the global operator new with a version that counts
// calls (and otherwise just uses malloc). We count while v3 processes a long
// random stream. Any std::vector growth, std::list node or hash-map node would
// show up in the count.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <new>

#include "obe/events.hpp"
#include "obe/sim/order_generator.hpp"
#include "obe/v1/order_book.hpp"
#include "obe/v3/order_book.hpp"
#include "obe/v4/order_book.hpp"

namespace {
std::atomic<long> g_allocations{0};
}

// Replace every plain form of new/delete so they all agree on malloc/free.
// (Aligned forms are not used by this code.)
void* operator new(std::size_t size) {
  ++g_allocations;
  if (void* p = std::malloc(size ? size : 1)) return p;
  throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return operator new(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  ++g_allocations;
  return std::malloc(size ? size : 1);
}
void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept { return operator new(size, tag); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace obe {
namespace {

template <class Book, class... Options>
long allocations_while_processing(const std::vector<sim::Command>& cmds, Options... options) {
  NullListener listener;
  Book book{listener, options...};
  const long before = g_allocations.load();
  for (const auto& c : cmds) sim::apply(book, c);
  return g_allocations.load() - before;
}

TEST(NoAllocation, V3NeverAllocatesWhileMatching) {
  const auto cmds = sim::OrderGenerator({.seed = 11}).generate(300'000);
  EXPECT_EQ(allocations_while_processing<v3::OrderBook>(cmds), 0);
}

TEST(NoAllocation, V4NeverAllocatesWhileMatching) {
  const auto cmds = sim::OrderGenerator({.seed = 12}).generate(300'000);
  EXPECT_EQ(allocations_while_processing<v4::BasicOrderBook<NullListener>>(cmds), 0);
}

TEST(NoAllocation, V4NeverAllocatesForIcebergAndStopOrdersEither) {
  const auto cmds = sim::OrderGenerator({.seed = 13, .owners = 5, .p_iceberg = 0.2, .p_stop = 0.1}).generate(300'000);
  EXPECT_EQ(allocations_while_processing<v4::BasicOrderBook<NullListener>>(cmds, StpPolicy::CancelOldest), 0);
}

TEST(NoAllocation, V1AllocatesForComparison) {
  // Sanity check that the counter works: v1 uses std::map/list/unordered_map.
  const auto cmds = sim::OrderGenerator({.seed = 11}).generate(10'000);
  EXPECT_GT(allocations_while_processing<v1::OrderBook>(cmds), 1000);
}

}  // namespace
}  // namespace obe
