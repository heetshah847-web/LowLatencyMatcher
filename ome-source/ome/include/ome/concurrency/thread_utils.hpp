#pragma once

#include <pthread.h>
#include <sched.h>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace ome {

// Count from the first CPU allowed by the original affinity mask, even if
// this thread is already pinned or is a child of a pinned thread.
inline bool pin_thread(unsigned ordinal) {
  static const cpu_set_t allowed = [] {
    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (sched_getaffinity(0, sizeof(mask), &mask) != 0) CPU_ZERO(&mask);
    return mask;
  }();
  const auto count = static_cast<unsigned>(CPU_COUNT(&allowed));
  if (!count) return false;
  ordinal %= count;
  for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (CPU_ISSET(cpu, &allowed) && ordinal-- == 0) {
      cpu_set_t target;
      CPU_ZERO(&target);
      CPU_SET(cpu, &target);
      return pthread_setaffinity_np(pthread_self(), sizeof(target), &target) == 0;
    }
  }
  return false;
}

inline void spin_pause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  _mm_pause();
#elif defined(__aarch64__)
  __asm__ __volatile__("yield");
#else
  sched_yield();
#endif
}

}  // namespace ome
