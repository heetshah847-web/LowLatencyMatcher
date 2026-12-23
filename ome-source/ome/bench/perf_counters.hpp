#pragma once

// Hardware counters through perf_event_open, for this thread only, user
// space only. Many VMs (including WSL2) expose no PMU: then available() is
// false, every reading is zero and callers print "n/a" instead.

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <cstring>

namespace ome::bench {

class PerfCounters {
 public:
  enum Event { kCycles, kInstructions, kBranches, kBranchMisses, kCount };

  PerfCounters() {
    constexpr std::uint64_t configs[kCount] = {
        PERF_COUNT_HW_CPU_CYCLES, PERF_COUNT_HW_INSTRUCTIONS, PERF_COUNT_HW_BRANCH_INSTRUCTIONS,
        PERF_COUNT_HW_BRANCH_MISSES};
    for (int e = 0; e < kCount; ++e) {
      perf_event_attr attr;
      std::memset(&attr, 0, sizeof(attr));
      attr.size = sizeof(attr);
      attr.type = PERF_TYPE_HARDWARE;
      attr.config = configs[e];
      attr.disabled = 1;
      attr.exclude_kernel = 1;
      attr.exclude_hv = 1;
      fds_[e] = static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0));
      if (fds_[e] < 0) available_ = false;
    }
    if (!available_) close_all();
  }
  PerfCounters(const PerfCounters&) = delete;
  PerfCounters& operator=(const PerfCounters&) = delete;
  ~PerfCounters() { close_all(); }

  [[nodiscard]] bool available() const { return available_; }

  void start() {
    if (!available_) return;
    for (int fd : fds_) ioctl(fd, PERF_EVENT_IOC_RESET, 0);
    for (int fd : fds_) ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
  }
  // Returns cycles, instructions, branches and branch misses since start().
  std::array<std::uint64_t, kCount> stop() {
    std::array<std::uint64_t, kCount> v{};
    if (!available_) return v;
    for (int fd : fds_) ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
    for (int e = 0; e < kCount; ++e) {
      if (read(fds_[e], &v[e], sizeof(v[e])) != sizeof(v[e])) v[e] = 0;
    }
    return v;
  }

 private:
  void close_all() {
    for (int& fd : fds_) {
      if (fd >= 0) close(fd);
      fd = -1;
    }
  }
  std::array<int, kCount> fds_{-1, -1, -1, -1};
  bool available_ = true;
};

}  // namespace ome::bench
