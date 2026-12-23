#pragma once

#include <chrono>
#include <cstdint>
#include <thread>

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#include <x86intrin.h>
#endif

namespace ome::bench {

// RDTSCP when the CPU has an invariant-enough TSC, calibrated against
// steady_clock over 100 ms; steady_clock otherwise. Readings include the
// timer's own overhead, so report it beside very short measurements.
class Timer {
  using Clock = std::chrono::steady_clock;

 public:
  Timer() {
#if defined(__x86_64__) || defined(__i386__)
    unsigned a, b, c, d;
    if (__get_cpuid(0x80000001, &a, &b, &c, &d) && (d & (1U << 27))) {
      use_tsc_ = true;
      auto start = Clock::now();
      const auto first = read();
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      const auto delta = read() - first;
      scale_ = std::chrono::duration<double, std::nano>(Clock::now() - start).count() / delta;
    }
#endif
  }
  [[nodiscard]] std::uint64_t read() const {
#if defined(__x86_64__) || defined(__i386__)
    if (use_tsc_) {
      unsigned aux;
      const auto t = __rdtscp(&aux);
      _mm_lfence();
      return t;
    }
#endif
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               Clock::now().time_since_epoch())
        .count();
  }
  [[nodiscard]] std::uint64_t nanoseconds(std::uint64_t delta) const {
    return static_cast<std::uint64_t>(delta * scale_ + 0.5);
  }
  [[nodiscard]] const char* name() const { return use_tsc_ ? "RDTSCP" : "steady_clock"; }

 private:
  bool use_tsc_ = false;
  double scale_ = 1;
};

}  // namespace ome::bench
