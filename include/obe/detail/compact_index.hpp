// detail/compact_index.hpp - v4's hash index from OrderId to pool slot.
//
// Same algorithm as OrderIndex (open addressing, linear probing, backward-
// shift deletion), but each entry is only the 4-byte slot number instead of a
// 16-byte {id, slot} pair. The id is not lost: it is already stored in the
// order itself, so the index asks the pool for it through `key_of(slot)`.
//
// Why bother? Hashing spreads ids over the WHOLE table, so every part of it is
// touched even when few orders are live. For 65,536 orders the table shrinks
// from 2 MB to 512 KB, which fits the L2 cache of a small laptop CPU. A lookup
// then reads the order from the pool to check the id, but cancel, modify and
// fill were about to read that order anyway. docs/windows-performance.md has
// the measurements that led to this.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "obe/types.hpp"

namespace obe::detail {

class CompactIndex {
 public:
  static constexpr std::uint32_t kNotFound = UINT32_MAX;

  // Room for `max_entries` live ids; the table stays at most half full.
  explicit CompactIndex(std::size_t max_entries)
      : capacity_(std::bit_ceil(max_entries * 2 < 16 ? std::size_t{16} : max_entries * 2)),
        mask_(capacity_ - 1),
        shift_(64 - std::countr_zero(capacity_)),
        slots_(capacity_, kNotFound) {}

  std::size_t size() const { return size_; }

  // key_of(slot) must return the OrderId stored in that pool slot.
  template <class KeyOf>
  std::uint32_t find(OrderId id, KeyOf&& key_of) const {
    for (std::size_t i = home(id);; i = (i + 1) & mask_) {
      const std::uint32_t slot = slots_[i];
      if (slot == kNotFound || key_of(slot) == id) return slot;
    }
  }

  // Caller guarantees `id` is not present and the table is not full.
  void insert(OrderId id, std::uint32_t slot) {
    std::size_t i = home(id);
    while (slots_[i] != kNotFound) i = (i + 1) & mask_;
    slots_[i] = slot;
    ++size_;
  }

  // Removes `slot`, which must be present under `id`. Call it while the pool
  // still holds the ids of all live orders.
  template <class KeyOf>
  void erase(OrderId id, std::uint32_t slot, KeyOf&& key_of) {
    std::size_t hole = home(id);
    while (slots_[hole] != slot) hole = (hole + 1) & mask_;
    // Backward-shift: pull later entries of this run into the hole, unless
    // that would move one in front of its home position.
    for (std::size_t j = (hole + 1) & mask_; slots_[j] != kNotFound; j = (j + 1) & mask_) {
      const std::size_t want = home(key_of(slots_[j]));
      if (((j - want) & mask_) >= ((j - hole) & mask_)) {
        slots_[hole] = slots_[j];
        hole = j;
      }
    }
    slots_[hole] = kNotFound;
    --size_;
  }

 private:
  // Fibonacci hashing, as in OrderIndex.
  std::size_t home(OrderId id) const {
    return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ull) >> shift_);
  }

  std::size_t                capacity_;
  std::size_t                mask_;
  int                        shift_;
  std::vector<std::uint32_t> slots_;
  std::size_t                size_ = 0;
};

}  // namespace obe::detail
