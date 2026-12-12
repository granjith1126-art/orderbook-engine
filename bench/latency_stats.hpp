// latency_stats.hpp - turn a list of latency samples into percentiles.
//
// Why percentiles and not the average?
//   In trading, the slow outliers are what lose money: if 1 request in 1,000
//   takes 50 microseconds, that is the moment the market moved. The median
//   (p50) shows typical speed; p99 and p99.9 show the tail. HFT firms care
//   most about the tail.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <vector>

namespace obe::bench {

struct LatencySummary {
  std::size_t   count = 0;
  double        mean_ns = 0;
  std::int64_t  min_ns = 0, p50_ns = 0, p90_ns = 0, p99_ns = 0, p999_ns = 0, p9999_ns = 0, max_ns = 0;
};

// Nearest-rank percentile on an already sorted vector. p is in [0, 100].
inline std::int64_t percentile(const std::vector<std::int64_t>& sorted, double p) {
  if (sorted.empty()) return 0;
  const double rank = std::ceil(p / 100.0 * static_cast<double>(sorted.size()));
  const std::size_t idx = rank <= 1 ? 0 : static_cast<std::size_t>(rank) - 1;
  return sorted[std::min(idx, sorted.size() - 1)];
}

// Sorts `samples` in place and summarises them.
inline LatencySummary summarize(std::vector<std::int64_t>& samples) {
  LatencySummary s;
  if (samples.empty()) return s;
  std::sort(samples.begin(), samples.end());
  s.count    = samples.size();
  s.mean_ns  = static_cast<double>(std::accumulate(samples.begin(), samples.end(), std::int64_t{0})) /
               static_cast<double>(samples.size());
  s.min_ns   = samples.front();
  s.p50_ns   = percentile(samples, 50);
  s.p90_ns   = percentile(samples, 90);
  s.p99_ns   = percentile(samples, 99);
  s.p999_ns  = percentile(samples, 99.9);
  s.p9999_ns = percentile(samples, 99.99);
  s.max_ns   = samples.back();
  return s;
}

}  // namespace obe::bench
