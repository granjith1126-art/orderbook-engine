// order_book_concept.hpp - the interface every order book version must offer.
//
// We plan several implementations (v1 std::map, v2 flat arrays, v3 memory
// pool, v4 cache-friendly layout). The tests, the benchmark and the demo are
// written as templates over this concept, so a new version only has to
// satisfy it to be tested and benchmarked against v1 with zero extra code.
//
// A C++20 "concept" is a compile-time check: if a type is missing one of these
// functions, the compiler says exactly which requirement failed.
#pragma once

#include <concepts>
#include <cstddef>
#include <optional>

#include "obe/events.hpp"
#include "obe/types.hpp"

namespace obe {

// (How a book is constructed is left out on purpose: v4 takes its listener
// type as a template parameter, so it is built from that type, not from a
// plain EventListener&.)
template <class Book>
concept OrderBook =
    requires(Book book, const Book cbook, OrderId id, Side side, Price price, Qty qty) {
      // Requests. Each returns true if accepted, false if rejected.
      { book.add_limit(id, side, price, qty) } -> std::same_as<bool>;
      { book.add_market(id, side, qty) } -> std::same_as<bool>;
      { book.cancel(id) } -> std::same_as<bool>;
      { book.modify(id, price, qty) } -> std::same_as<bool>;

      // Read-only queries.
      { cbook.best_bid() } -> std::same_as<std::optional<Price>>;
      { cbook.best_ask() } -> std::same_as<std::optional<Price>>;
      { cbook.top_of_book() } -> std::same_as<TopOfBook>;
      { cbook.volume_at(side, price) } -> std::same_as<Qty>;
      { cbook.order_count() } -> std::same_as<std::size_t>;
      { cbook.level_count(side) } -> std::same_as<std::size_t>;
    };

}  // namespace obe
