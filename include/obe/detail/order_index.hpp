// detail/order_index.hpp - a fixed-size hash map from OrderId to a slot
// number, which never allocates memory after construction.
//
// Why not std::unordered_map?
//   unordered_map allocates a new node for every insert and frees it on
//   erase. Allocation takes tens to hundreds of nanoseconds and sometimes
//   much longer (when the allocator has to ask the OS for memory). That
//   shows up as the slow tail (p99.99) of the latency.
//
// How this one works ("open addressing with linear probing"):
//   * One flat array of entries, size a power of two, allocated up front.
//   * hash(id) picks a starting slot. If it is taken, try the next one, and
//     so on (wrapping around). Lookups walk the same path.
//   * The table is kept at most half full, so paths stay short.
//   * Erase uses "backward-shift deletion": after emptying a slot, later
//     entries of the same probe run are moved back so no gaps break a run.
//     This avoids "tombstone" markers that would slowly fill the table.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "obe/types.hpp"

namespace obe::detail {

class OrderIndex {
 public:
  static constexpr std::uint32_t kNotFound = UINT32_MAX;

  // Room for `max_entries` live ids.
  explicit OrderIndex(std::size_t max_entries)
      : capacity_(std::bit_ceil(max_entries * 2 < 16 ? std::size_t{16} : max_entries * 2)),
        mask_(capacity_ - 1),
        shift_(64 - std::countr_zero(capacity_)),
        entries_(capacity_) {}

  std::size_t size() const { return size_; }

  std::uint32_t find(OrderId id) const {
    for (std::size_t i = home(id);; i = (i + 1) & mask_) {
      const Entry& e = entries_[i];
      if (e.value == kNotFound) return kNotFound;  // reached an empty slot
      if (e.key == id) return e.value;
    }
  }

  bool contains(OrderId id) const { return find(id) != kNotFound; }

  // Caller guarantees `id` is not present and the table is not full.
  void insert(OrderId id, std::uint32_t value) {
    std::size_t i = home(id);
    while (entries_[i].value != kNotFound) i = (i + 1) & mask_;
    entries_[i] = Entry{id, value};
    ++size_;
  }

  void erase(OrderId id) {
    std::size_t i = home(id);
    while (entries_[i].key != id || entries_[i].value == kNotFound) {
      if (entries_[i].value == kNotFound) return;  // not present
      i = (i + 1) & mask_;
    }
    // Backward-shift: pull later entries of this run into the hole.
    std::size_t hole = i;
    for (std::size_t j = (hole + 1) & mask_; entries_[j].value != kNotFound; j = (j + 1) & mask_) {
      const std::size_t want = home(entries_[j].key);
      // Can entry j move to `hole`? Only if its home is not strictly
      // between hole and j (cyclically); otherwise lookups would miss it.
      const bool between = (hole <= j) ? (hole < want && want <= j) : (hole < want || want <= j);
      if (!between) {
        entries_[hole] = entries_[j];
        hole = j;
      }
    }
    entries_[hole] = Entry{};
    --size_;
  }

 private:
  struct Entry {
    OrderId       key = 0;
    std::uint32_t value = kNotFound;  // kNotFound marks an empty slot
  };

  // Fibonacci hashing: multiply by 2^64/phi and keep the top bits. Spreads
  // sequential ids (1, 2, 3, ...) evenly across the table.
  std::size_t home(OrderId id) const {
    return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ull) >> shift_);
  }

  std::size_t        capacity_;
  std::size_t        mask_;
  int                shift_;
  std::vector<Entry> entries_;
  std::size_t        size_ = 0;
};

}  // namespace obe::detail
