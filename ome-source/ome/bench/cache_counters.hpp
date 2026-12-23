#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <utility>

#if defined(__linux__)
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace ome::bench {

// User-space hardware counters for the calling thread through
// perf_event_open, read around a measured region. Any counter the kernel or
// hypervisor refuses stays closed and reports as unavailable, so callers
// print "n/a" instead of a made-up number.
class CacheCounters {
 public:
  enum Event { Cycles, Instructions, L1dMisses, LlcMisses, kEvents };
  static constexpr std::array<const char*, kEvents> kNames{"cycles", "instructions",
                                                           "L1d-read-misses", "LLC-read-misses"};

  CacheCounters() {
#if defined(__linux__)
    constexpr auto cache = [](unsigned id) {
      return id | (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16);
    };
    const std::array<std::pair<unsigned, unsigned long long>, kEvents> config{{
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES},
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS},
        {PERF_TYPE_HW_CACHE, cache(PERF_COUNT_HW_CACHE_L1D)},
        {PERF_TYPE_HW_CACHE, cache(PERF_COUNT_HW_CACHE_LL)},
    }};
    for (int e = 0; e < kEvents; ++e) {
      perf_event_attr attr;
      std::memset(&attr, 0, sizeof attr);
      attr.size = sizeof attr;
      attr.type = config[e].first;
      attr.config = config[e].second;
      attr.disabled = 1;
      attr.exclude_kernel = 1;
      attr.exclude_hv = 1;
      fd_[e] = static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0));
      // Some CPUs (AMD Zen under WSL2 here) expose no last-level cache event.
      // Fall back to the generic hardware cache-miss event and say so.
      if (e == LlcMisses && fd_[e] < 0) {
        attr.type = PERF_TYPE_HARDWARE;
        attr.config = PERF_COUNT_HW_CACHE_MISSES;
        fd_[e] = static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0));
        generic_llc_ = fd_[e] >= 0;
      }
    }
#endif
  }
  CacheCounters(const CacheCounters&) = delete;
  CacheCounters& operator=(const CacheCounters&) = delete;
  ~CacheCounters() {
#if defined(__linux__)
    for (int fd : fd_)
      if (fd >= 0) close(fd);
#endif
  }

  [[nodiscard]] bool available(Event e) const noexcept { return fd_[e] >= 0; }
  [[nodiscard]] const char* name(Event e) const noexcept {
    return e == LlcMisses && generic_llc_ ? "cache-misses(generic)" : kNames[e];
  }

  void start() noexcept {
#if defined(__linux__)
    for (int fd : fd_)
      if (fd >= 0) {
        ioctl(fd, PERF_EVENT_IOC_RESET, 0);
        ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
      }
#endif
  }
  // Adds this region's counts to `totals`.
  void stop(std::array<std::uint64_t, kEvents>& totals) noexcept {
#if defined(__linux__)
    for (int e = 0; e < kEvents; ++e)
      if (fd_[e] >= 0) {
        ioctl(fd_[e], PERF_EVENT_IOC_DISABLE, 0);
        std::uint64_t value = 0;
        if (read(fd_[e], &value, sizeof value) == sizeof value) totals[e] += value;
      }
#else
    (void)totals;
#endif
  }

 private:
  std::array<int, kEvents> fd_{-1, -1, -1, -1};
  bool generic_llc_ = false;
};

}  // namespace ome::bench
