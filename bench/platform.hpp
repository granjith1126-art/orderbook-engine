// platform.hpp - ask the operating system to leave the benchmark alone.
#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__linux__)
#include <sched.h>
#endif

namespace obe::bench {

// Windows may run a process that has no visible window in a power-saving mode
// ("EcoQoS") at a lower clock speed. Opt out, and ask for high priority.
inline void request_full_speed() {
#ifdef _WIN32
  PROCESS_POWER_THROTTLING_STATE state{};
  state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
  state.StateMask = 0;
  SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof state);
  SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
#endif
}

// Keep this thread on one core, so it does not lose its caches by moving.
inline bool pin_to_cpu([[maybe_unused]] int cpu) {
#ifdef _WIN32
  return cpu >= 0 && cpu < 64 && SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu) != 0;
#elif defined(__linux__)
  if (cpu < 0 || cpu >= CPU_SETSIZE) return false;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  return sched_setaffinity(0, sizeof set, &set) == 0;
#else
  return false;  // macOS has no way to do this
#endif
}

}  // namespace obe::bench
