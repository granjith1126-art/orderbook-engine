// bench_main.cpp - throughput and latency benchmark for the order book.
//
// Usage:
//   obe_bench [--runs R] [--orders N] [--warmup N] [--seed S] [--cpu C] [--csv FILE]
//
// What it does:
//   1. Generates a realistic request stream up front (so generating random
//      numbers is not part of what we measure).
//   2. Latency run: times every single request and collects percentiles,
//      overall and per request type.
//   3. Throughput run: a fresh book processes the same stream with no timing
//      inside the loop, giving requests per second.
//   Both first replay a warm-up section so the book has realistic depth and
//   the CPU caches/branch predictors are warm.
//   4. Repeats this R times and reports the median. The versions take turns
//      (v1 v2 v3 v4, then v2 v3 v4 v1, ...) instead of running R times each. A
//      laptop slows down as it heats up, and with a fixed order that would
//      always punish whichever version runs last.
//
// The runner is a template over the OrderBook concept: to benchmark a new
// version, add one line in main().
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
#include "platform.hpp"
#include "timer.hpp"

namespace {

using obe::bench::LatencySummary;
using obe::sim::Command;

struct Options {
  std::size_t   runs   = 5;
  std::size_t   orders = 1'000'000;
  std::size_t   warmup = 200'000;
  std::uint64_t seed   = 42;
  int           cpu    = -1;  // -1: let the operating system choose
  std::string   csv;          // optional: append one row per run here (for graphs)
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
    else if (arg == "--runs")   o.runs   = std::max<std::size_t>(1, std::strtoull(value(), nullptr, 10));
    else if (arg == "--warmup") o.warmup = std::strtoull(value(), nullptr, 10);
    else if (arg == "--seed")   o.seed   = std::strtoull(value(), nullptr, 10);
    else if (arg == "--cpu")    o.cpu    = std::atoi(value());
    else if (arg == "--csv")    o.csv    = value();
    else {
      std::fprintf(stderr,
                   "usage: %s [--runs R] [--orders N] [--warmup N] [--seed S] [--cpu C] [--csv FILE]\n",
                   argv[0]);
      std::exit(arg == "--help" || arg == "-h" ? 0 : 2);
    }
  }
  return o;
}

// The result of one run of one version.
struct RunResult {
  double         ops_per_sec = 0;
  LatencySummary all;
  LatencySummary by_type[4];
  std::size_t    accepted = 0;  // reported, so the compiler cannot skip the work
  std::size_t    final_orders = 0;
};

template <obe::OrderBook Book>
RunResult run_once(const std::vector<Command>& cmds, const Options& opt, double ns_per_tick) {
  RunResult result;

  // ---- Latency run -------------------------------------------------------
  {
    std::vector<std::int64_t> all;
    std::vector<std::int64_t> by_type[4];
    all.reserve(opt.orders);
    for (auto& samples : by_type) samples.reserve(opt.orders);
    obe::NullListener listener;
    Book book{listener};
    for (std::size_t i = 0; i < opt.warmup; ++i) result.accepted += obe::sim::apply(book, cmds[i]);

    for (std::size_t i = opt.warmup; i < cmds.size(); ++i) {
      const std::uint64_t t0 = obe::bench::ticks_begin();
      result.accepted += obe::sim::apply(book, cmds[i]);
      const std::uint64_t t1 = obe::bench::ticks_end();
      const auto ns = static_cast<std::int64_t>(static_cast<double>(t1 - t0) * ns_per_tick + 0.5);
      all.push_back(ns);
      by_type[static_cast<int>(cmds[i].type)].push_back(ns);
    }
    result.final_orders = book.order_count();
    result.all = obe::bench::summarize(all);
    for (int t = 0; t < 4; ++t) result.by_type[t] = obe::bench::summarize(by_type[t]);
  }

  // ---- Throughput run ----------------------------------------------------
  {
    obe::NullListener listener;
    Book book{listener};
    for (std::size_t i = 0; i < opt.warmup; ++i) result.accepted += obe::sim::apply(book, cmds[i]);

    const std::int64_t t0 = obe::bench::clock_ns();
    for (std::size_t i = opt.warmup; i < cmds.size(); ++i) result.accepted += obe::sim::apply(book, cmds[i]);
    const std::int64_t t1 = obe::bench::clock_ns();
    result.ops_per_sec = static_cast<double>(opt.orders) * 1e9 / static_cast<double>(t1 - t0);
  }
  return result;
}

struct Version {
  const char* name;
  RunResult (*run)(const std::vector<Command>&, const Options&, double);
  std::vector<RunResult> results{};
};

// Median over all runs of whatever number `get` picks out of a run.
template <class Get>
double median(const std::vector<RunResult>& results, Get get) {
  std::vector<double> v;
  for (const RunResult& r : results) v.push_back(static_cast<double>(get(r)));
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

template <class Pick>  // Pick: RunResult -> LatencySummary (all requests, or one type)
void print_row(const char* label, const std::vector<RunResult>& results, Pick pick) {
  auto med = [&](auto LatencySummary::* field) {
    return median(results, [&](const RunResult& r) { return pick(r).*field; });
  };
  std::printf("  %-8s %9zu %6.0f %6.0f %6.0f %6.0f %7.0f %8.0f %9.0f\n", label, pick(results[0]).count,
              med(&LatencySummary::mean_ns), med(&LatencySummary::p50_ns), med(&LatencySummary::p90_ns),
              med(&LatencySummary::p99_ns), med(&LatencySummary::p999_ns), med(&LatencySummary::p9999_ns),
              med(&LatencySummary::max_ns));
}

void report(const Version& v) {
  const double ops = median(v.results, [](const RunResult& r) { return r.ops_per_sec; });
  const auto [lo, hi] = std::minmax_element(
      v.results.begin(), v.results.end(),
      [](const RunResult& a, const RunResult& b) { return a.ops_per_sec < b.ops_per_sec; });

  std::printf("\n=== %s ===\n", v.name);
  std::printf("throughput: %.2f million requests/sec  (range %.2f to %.2f, %.1f ns/request)\n", ops / 1e6,
              lo->ops_per_sec / 1e6, hi->ops_per_sec / 1e6, 1e9 / ops);
  std::printf("resting orders at end: %zu   (accepted counter %zu)\n", v.results[0].final_orders,
              v.results[0].accepted);
  std::printf("latency per request in nanoseconds:\n");
  std::printf("  %-8s %9s %6s %6s %6s %6s %7s %8s %9s\n", "type", "count", "mean", "p50", "p90", "p99", "p99.9",
              "p99.99", "max");
  print_row("all", v.results, [](const RunResult& r) { return r.all; });
  const char* names[4] = {"limit", "market", "cancel", "modify"};
  for (int t = 0; t < 4; ++t) {
    print_row(names[t], v.results, [t](const RunResult& r) { return r.by_type[t]; });
  }
}

void write_csv(const std::vector<Version>& versions, const Options& opt) {
  const bool new_file = !std::ifstream(opt.csv).good();
  std::ofstream out(opt.csv, std::ios::app);
  if (new_file) out << "version,orders,throughput_ops,mean_ns,p50_ns,p90_ns,p99_ns,p999_ns,p9999_ns,max_ns\n";
  for (const Version& v : versions) {
    for (const RunResult& r : v.results) {
      out << v.name << ',' << opt.orders << ',' << static_cast<std::int64_t>(r.ops_per_sec) << ','
          << r.all.mean_ns << ',' << r.all.p50_ns << ',' << r.all.p90_ns << ',' << r.all.p99_ns << ','
          << r.all.p999_ns << ',' << r.all.p9999_ns << ',' << r.all.max_ns << '\n';
    }
  }
  std::printf("\n%zu rows appended to %s\n", versions.size() * opt.runs, opt.csv.c_str());
}

}  // namespace

int main(int argc, char** argv) {
  const Options opt = parse_args(argc, argv);
  obe::bench::request_full_speed();
  if (opt.cpu >= 0 && !obe::bench::pin_to_cpu(opt.cpu)) {
    std::fprintf(stderr, "warning: could not pin to CPU %d\n", opt.cpu);
  }

  std::printf("generating %zu warm-up + %zu measured requests (seed %llu)...\n", opt.warmup, opt.orders,
              static_cast<unsigned long long>(opt.seed));
  const std::vector<Command> cmds =
      obe::sim::OrderGenerator({.seed = opt.seed}).generate(opt.warmup + opt.orders);

  // How long does reading the clock itself take? It is included in every
  // latency below, so print it to show how much of a result is clock noise.
  const double ns_per_tick = obe::bench::measure_ns_per_tick();
  std::vector<std::int64_t> overhead(100'000);
  for (auto& ns : overhead) {
    const std::uint64_t t0 = obe::bench::ticks_begin();
    const std::uint64_t t1 = obe::bench::ticks_end();
    ns = static_cast<std::int64_t>(static_cast<double>(t1 - t0) * ns_per_tick + 0.5);
  }
  std::printf("clock overhead: ~%lld ns per measurement (included in the latencies below)\n",
              static_cast<long long>(obe::bench::summarize(overhead).p50_ns));

  std::vector<Version> versions = {
      {"v1 std::map", run_once<obe::v1::OrderBook>},
      {"v2 array levels", run_once<obe::v2::OrderBook>},
      {"v3 memory pool", run_once<obe::v3::OrderBook>},
      // v4 is told the listener type, so empty NullListener calls compile away.
      {"v4 cache-friendly", run_once<obe::v4::BasicOrderBook<obe::NullListener>>},
  };
  for (std::size_t run = 0; run < opt.runs; ++run) {
    for (std::size_t i = 0; i < versions.size(); ++i) {
      Version& v = versions[(run + i) % versions.size()];
      v.results.push_back(v.run(cmds, opt, ns_per_tick));
    }
  }

  std::printf("median of %zu runs\n", opt.runs);
  for (const Version& v : versions) report(v);
  if (!opt.csv.empty()) write_csv(versions, opt);
  return 0;
}
