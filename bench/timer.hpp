// timer.hpp - a clock fine enough to time a single ~50 ns request.
//
// std::chrono::steady_clock is not good enough everywhere: on Windows it
// advances in steps of 100 ns, so a 60 ns request reads as 0 or 100. On x86 we
// read the CPU's time-stamp counter instead (the rdtsc instruction). It ticks
// at a constant rate on all modern CPUs, whatever the current clock speed.
// Other CPUs fall back to steady_clock.
#pragma once

#include <chrono>
#include <cstdint>

#if defined(_M_X64)
#include <intrin.h>
#define OBE_HAS_TSC 1
#elif defined(__x86_64__)
#include <x86intrin.h>
#define OBE_HAS_TSC 1
#else
#define OBE_HAS_TSC 0
#endif

namespace obe::bench {

using Clock = std::chrono::steady_clock;

inline std::int64_t clock_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

// The fences stop the CPU from moving the timed work outside the two reads
// (it executes instructions out of order).
inline std::uint64_t ticks_begin() {
#if OBE_HAS_TSC
  _mm_lfence();
  const std::uint64_t t = __rdtsc();
  _mm_lfence();
  return t;
#else
  return static_cast<std::uint64_t>(clock_ns());
#endif
}

inline std::uint64_t ticks_end() {
#if OBE_HAS_TSC
  unsigned int cpu;
  const std::uint64_t t = __rdtscp(&cpu);  // waits for earlier instructions to finish
  _mm_lfence();
  return t;
#else
  return static_cast<std::uint64_t>(clock_ns());
#endif
}

// Nanoseconds per tick, measured against steady_clock for 100 ms.
inline double measure_ns_per_tick() {
#if OBE_HAS_TSC
  const std::int64_t  start_ns = clock_ns();
  const std::uint64_t start = ticks_begin();
  std::int64_t now_ns = start_ns;
  while (now_ns - start_ns < 100'000'000) now_ns = clock_ns();
  return static_cast<double>(now_ns - start_ns) / static_cast<double>(ticks_end() - start);
#else
  return 1.0;
#endif
}

}  // namespace obe::bench
