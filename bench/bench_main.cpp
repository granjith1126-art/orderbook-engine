// bench_main.cpp - throughput and latency benchmark for the order book.
//
// Usage:
//   obe_bench [--orders N] [--warmup N] [--seed S] [--csv FILE]
//
// What it does:
//   1. Generates a realistic request stream up front (so generating random
//      numbers is not part of what we measure).
//   2. Latency run: times every single request with steady_clock and reports
//      percentiles, overall and per request type.
//   3. Throughput run: a fresh book processes the same stream with no timing
//      inside the loop, giving requests per second.
//   Both runs first replay a warm-up section so the book has realistic depth
//   and the CPU caches/branch predictors are warm.
//
// The runner is a template over the OrderBook concept: to benchmark a new
// version, add one line in main().
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "latency_stats.hpp"
#include "obe/events.hpp"
#include "obe/order_book_concept.hpp"
#include "obe/sim/order_generator.hpp"
#include "obe/v1/order_book.hpp"
#include "obe/v2/order_book.hpp"
#include "obe/v3/order_book.hpp"
#include "obe/v4/order_book.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using obe::bench::LatencySummary;
using obe::sim::Command;
using obe::sim::CommandType;

struct Options {
  std::size_t   orders = 1'000'000;
  std::size_t   warmup = 200'000;
  std::uint64_t seed   = 42;
  std::string   csv;  // optional: append summary rows here (for graphs)
};

Options parse_args(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    auto value = [&]() -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", argv[i]);
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--orders")      o.orders = std::strtoull(value(), nullptr, 10);
    else if (arg == "--warmup") o.warmup = std::strtoull(value(), nullptr, 10);
    else if (arg == "--seed")   o.seed   = std::strtoull(value(), nullptr, 10);
    else if (arg == "--csv")    o.csv    = value();
    else {
      std::fprintf(stderr, "usage: %s [--orders N] [--warmup N] [--seed S] [--csv FILE]\n", argv[0]);
      std::exit(arg == "--help" || arg == "-h" ? 0 : 2);
    }
  }
  return o;
}

std::int64_t ns_between(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count();
}

// How long does reading the clock itself take? Subtracting nothing, but
// printing it tells the reader how much of a ~100 ns result is clock noise.
std::int64_t clock_overhead_ns() {
  std::vector<std::int64_t> s(100'000);
  for (auto& x : s) {
    const auto a = Clock::now();
    const auto b = Clock::now();
    x = ns_between(a, b);
  }
  return obe::bench::summarize(s).p50_ns;
}

void print_row(const char* label, const LatencySummary& s) {
  std::printf("  %-10s %9zu %8.0f %6lld %6lld %6lld %7lld %8lld %9lld\n", label, s.count, s.mean_ns,
              static_cast<long long>(s.p50_ns), static_cast<long long>(s.p90_ns),
              static_cast<long long>(s.p99_ns), static_cast<long long>(s.p999_ns),
              static_cast<long long>(s.p9999_ns), static_cast<long long>(s.max_ns));
}

template <obe::OrderBook Book>
void run(const char* name, const std::vector<Command>& cmds, const Options& opt) {
  std::printf("\n=== %s ===\n", name);
  std::size_t accepted = 0;  // used so the compiler cannot skip the work

  // ---- Latency run -------------------------------------------------------
  std::vector<std::int64_t> all;
  std::vector<std::int64_t> by_type[4];
  all.reserve(opt.orders);
  std::size_t final_orders = 0;
  {
    obe::NullListener listener;
    Book book{listener};
    for (std::size_t i = 0; i < opt.warmup; ++i) accepted += obe::sim::apply(book, cmds[i]);

    for (std::size_t i = opt.warmup; i < cmds.size(); ++i) {
      const auto t0 = Clock::now();
      accepted += obe::sim::apply(book, cmds[i]);
      const auto t1 = Clock::now();
      const std::int64_t ns = ns_between(t0, t1);
      all.push_back(ns);
      by_type[static_cast<int>(cmds[i].type)].push_back(ns);
    }
    final_orders = book.order_count();
  }

  // ---- Throughput run ----------------------------------------------------
  double ops_per_sec = 0;
  {
    obe::NullListener listener;
    Book book{listener};
    for (std::size_t i = 0; i < opt.warmup; ++i) accepted += obe::sim::apply(book, cmds[i]);

    const auto t0 = Clock::now();
    for (std::size_t i = opt.warmup; i < cmds.size(); ++i) accepted += obe::sim::apply(book, cmds[i]);
    const auto t1 = Clock::now();
    const double secs = static_cast<double>(ns_between(t0, t1)) / 1e9;
    ops_per_sec = static_cast<double>(opt.orders) / secs;
  }

  // ---- Report ------------------------------------------------------------
  const LatencySummary total = obe::bench::summarize(all);
  std::printf("throughput: %.2f million requests/sec  (%.1f ns/request average)\n", ops_per_sec / 1e6,
              1e9 / ops_per_sec);
  std::printf("resting orders at end: %zu   (accepted counter %zu)\n", final_orders, accepted);
  std::printf("latency per request in nanoseconds:\n");
  std::printf("  %-10s %9s %8s %6s %6s %6s %7s %8s %9s\n", "type", "count", "mean", "p50", "p90", "p99",
              "p99.9", "p99.99", "max");
  print_row("all", total);
  const char* names[4] = {"limit", "market", "cancel", "modify"};
  for (int t = 0; t < 4; ++t) {
    print_row(names[t], obe::bench::summarize(by_type[t]));
  }

  if (!opt.csv.empty()) {
    const bool new_file = !std::ifstream(opt.csv).good();
    std::ofstream out(opt.csv, std::ios::app);
    if (new_file) out << "version,orders,throughput_ops,mean_ns,p50_ns,p90_ns,p99_ns,p999_ns,p9999_ns,max_ns\n";
    out << name << ',' << opt.orders << ',' << static_cast<std::int64_t>(ops_per_sec) << ','
        << total.mean_ns << ',' << total.p50_ns << ',' << total.p90_ns << ',' << total.p99_ns << ','
        << total.p999_ns << ',' << total.p9999_ns << ',' << total.max_ns << '\n';
    std::printf("summary appended to %s\n", opt.csv.c_str());
  }
}

}  // namespace

int main(int argc, char** argv) {
  const Options opt = parse_args(argc, argv);

  std::printf("generating %zu warm-up + %zu measured requests (seed %llu)...\n", opt.warmup, opt.orders,
              static_cast<unsigned long long>(opt.seed));
  obe::sim::OrderGenerator gen({.seed = opt.seed});
  const std::vector<Command> cmds = gen.generate(opt.warmup + opt.orders);
  std::printf("clock overhead: ~%lld ns per measurement (included in the numbers below)\n",
              static_cast<long long>(clock_overhead_ns()));

  run<obe::v1::OrderBook>("v1 std::map", cmds, opt);
  run<obe::v2::OrderBook>("v2 array levels", cmds, opt);
  run<obe::v3::OrderBook>("v3 memory pool", cmds, opt);
  // v4 is told the listener type, so empty NullListener calls compile away.
  run<obe::v4::BasicOrderBook<obe::NullListener>>("v4 cache-friendly", cmds, opt);
  return 0;
}
