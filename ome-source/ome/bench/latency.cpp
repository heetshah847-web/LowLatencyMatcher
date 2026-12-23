#include <array>
#include <charconv>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <string_view>
#include <thread>

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#include <x86intrin.h>
#endif

#include "bench/histogram.hpp"
#include "bench/workload.hpp"
#include "ome/concurrency/thread_utils.hpp"

namespace {
using Clock = std::chrono::steady_clock;

class Timer {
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

void row(std::string_view label, const ome::Histogram& h) {
  std::cout << std::left << std::setw(14) << label << std::right << std::setw(12) << h.count();
  for (double p : {50., 90., 99., 99.9, 100.}) std::cout << std::setw(12) << h.percentile(p);
  std::cout << '\n';
}
}  // namespace

int main(int argc, char** argv) {
  std::uint64_t count = 1000000;
  if (argc > 1) {
    const std::string_view arg(argv[1]);
    const auto* end = arg.data() + arg.size();
    const auto result = std::from_chars(arg.data(), end, count);
    if (argc > 2 || result.ec != std::errc{} || result.ptr != end || !count) {
      std::cerr << "usage: ome_latency [positive count]\n";
      return 2;
    }
  }
  const bool pinned = ome::pin_thread(0);
  Timer timer;
  ome::bench::Workload w;
  const auto requests = ome::bench::flow();
  for (int i = 0; i < 5; ++i)
    for (const auto& request : requests) w.run(request);
  std::array<ome::Histogram, 4> samples{};
  auto start = Clock::now();
  for (std::uint64_t i = 0; i < count; ++i) {
    const auto& r = requests[i % requests.size()];
    const auto first = timer.read();
    w.run(r);
    const auto delta = timer.read() - first;
    const auto ns = timer.nanoseconds(delta);
    samples[0].add(ns);
    samples[i % 20 < 14 ? 1 : i % 20 < 19 ? 2 : 3].add(ns);
  }
  auto seconds = std::chrono::duration<double>(Clock::now() - start).count();
  if (!w.engine.valid()) return 1;
  std::cout << (ome::bench::kOptimized ? "flat" : "tree") << " clock=" << timer.name()
            << " pinned=" << std::boolalpha << pinned << " throughput=" << std::fixed
            << std::setprecision(0) << count / seconds << " requests/s\n";
  std::cout << "operation            count         p50         p90         p99       p99.9    "
               "     max  (ns)\n";
  row("all", samples[0]);
  row("add", samples[1]);
  row("cancel", samples[2]);
  row("market", samples[3]);
}
