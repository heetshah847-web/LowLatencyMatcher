// P24 branch lab: when does a branchless marketability check beat the
// readable if/else?
//
// Each stream holds `orders` incoming limits against a fixed top of book
// (bid 999, ask 1001). Sides alternate, so the side test is predictable
// (pass "random" as the last argument to draw sides by a fair coin). A
// fraction u of orders is "unpredictable": marketable or resting by a fair
// coin. The rest are predictable resting orders. A perfect predictor can't do
// better than u/2 mispredictions per order on the readable kernel (plus 1/2
// for the side test when sides are random).
//
// For every u both kernels run on the identical stream, alternating which
// goes first, for `repetitions` rounds. Reported: median, min and max
// nanoseconds per order, TSC ticks per order and, when the kernel exposes a
// PMU, core cycles and branch misses per order.
//
//   ome_branch_lab [orders] [repetitions] [cpu] [seed] [alternate|random]
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string_view>
#include <vector>

#include "bench/branch_kernels.hpp"
#include "bench/perf_counters.hpp"
#include "bench/timer.hpp"
#include "ome/concurrency/thread_utils.hpp"

namespace {
using ome::bench::Incoming;
using ome::bench::Routed;
using Clock = std::chrono::steady_clock;
constexpr ome::Price kBid = 999;
constexpr ome::Price kAsk = 1001;

std::vector<Incoming> make_stream(std::size_t n, double unpredictable, std::uint64_t seed,
                                  bool random_sides) {
  std::mt19937_64 rng(seed);
  std::uniform_real_distribution<double> coin(0, 1);
  std::uniform_int_distribution<int> depth(0, 4);
  std::vector<Incoming> v(n);
  for (std::size_t i = 0; i < n; ++i) {
    auto& o = v[i];
    const bool sell = random_sides ? coin(rng) < 0.5 : i % 2 != 0;
    o.side = sell ? ome::Side::Sell : ome::Side::Buy;
    o.qty = 1 + static_cast<ome::Quantity>(i % 7);
    const bool marketable = coin(rng) < unpredictable && coin(rng) < 0.5;
    const auto d = depth(rng);
    if (o.side == ome::Side::Buy) {
      o.price = marketable ? kAsk + d : kBid - d;
    } else {
      o.price = marketable ? kBid - d : kAsk + d;
    }
  }
  return v;
}

struct Sample {
  double ns, ticks, cycles, misses, branches;
};

using Kernel = Routed (*)(std::span<const Incoming>, ome::Price, ome::Price, std::uint32_t*,
                          std::uint32_t*);

Sample run(Kernel k, const std::vector<Incoming>& in, std::vector<std::uint32_t>& a,
           std::vector<std::uint32_t>& b, const ome::bench::Timer& timer,
           ome::bench::PerfCounters& pmu, Routed& out) {
  const auto n = static_cast<double>(in.size());
  pmu.start();
  const auto t0 = timer.read();
  const auto c0 = Clock::now();
  out = k(in, kBid, kAsk, a.data(), b.data());
  const auto c1 = Clock::now();
  const auto t1 = timer.read();
  const auto hw = pmu.stop();
  return {std::chrono::duration<double, std::nano>(c1 - c0).count() / n, (t1 - t0) / n,
          hw[ome::bench::PerfCounters::kCycles] / n,
          hw[ome::bench::PerfCounters::kBranchMisses] / n,
          hw[ome::bench::PerfCounters::kBranches] / n};
}

double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}
}  // namespace

int main(int argc, char** argv) {
  const std::size_t orders = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : (1U << 20);
  const unsigned reps = argc > 2 ? static_cast<unsigned>(std::strtoul(argv[2], nullptr, 10)) : 15;
  const unsigned cpu = argc > 3 ? static_cast<unsigned>(std::strtoul(argv[3], nullptr, 10)) : 2;
  const std::uint64_t seed = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 42;
  const bool random_sides = argc > 5 && std::string_view(argv[5]) == "random";
  if (orders == 0 || reps == 0) return 2;
  ome::pin_thread(cpu);
  const ome::bench::Timer timer;
  ome::bench::PerfCounters pmu;
  std::printf("P24 branch lab: %zu orders per stream, %u repetitions, CPU %u, seed %llu, %s sides\n",
              orders, reps, cpu, static_cast<unsigned long long>(seed),
              random_sides ? "random" : "alternating");
  std::printf("timer %s; hardware counters %s\n\n", timer.name(),
              pmu.available() ? "available" : "n/a (perf_event_open failed: no PMU in this VM)");
  std::printf("%7s %10s | %-10s %8s %8s %8s %8s %8s %8s\n", "unpred", "expected", "kernel",
              "ns/ord", "min", "max", "tsc/ord", "cyc/ord", "miss/ord");
  std::printf("%7s %10s |\n", "u", "miss/ord");

  std::vector<std::uint32_t> a(orders), b(orders);
  const double ratios[] = {0, 0.01, 0.02, 0.05, 0.10, 0.25, 0.50, 1.00};
  for (double u : ratios) {
    const auto in = make_stream(orders, u, seed, random_sides);
    Routed r1, r2;
    run(ome::bench::route_branchy, in, a, b, timer, pmu, r1);  // warm caches
    run(ome::bench::route_branchless, in, a, b, timer, pmu, r2);
    if (r1.marketable != r2.marketable || r1.resting != r2.resting) {
      std::fprintf(stderr, "kernels disagree at u=%.2f\n", u);
      return 1;
    }
    std::vector<Sample> s[2];
    for (unsigned rep = 0; rep < reps; ++rep) {
      for (int j = 0; j < 2; ++j) {
        const int k = (rep + j) % 2;
        s[k].push_back(run(k == 0 ? ome::bench::route_branchy : ome::bench::route_branchless, in,
                           a, b, timer, pmu, k == 0 ? r1 : r2));
      }
    }
    for (int k = 0; k < 2; ++k) {
      std::vector<double> ns, ticks, cycles, misses;
      for (const auto& x : s[k]) {
        ns.push_back(x.ns);
        ticks.push_back(x.ticks);
        cycles.push_back(x.cycles);
        misses.push_back(x.misses);
      }
      const auto [lo, hi] = std::minmax_element(ns.begin(), ns.end());
      char cyc[16] = "n/a", miss[16] = "n/a";
      if (pmu.available()) {
        std::snprintf(cyc, sizeof(cyc), "%.2f", median(cycles));
        std::snprintf(miss, sizeof(miss), "%.4f", median(misses));
      }
      if (k == 0) {
        std::printf("%6.0f%% %10.3f | ", u * 100, u / 2 + (random_sides ? 0.5 : 0));
      } else {
        std::printf("%7s %10s | ", "", "");
      }
      std::printf("%-10s %8.3f %8.3f %8.3f %8.2f %8s %8s\n", k == 0 ? "branchy" : "branchless",
                  median(ns), *lo, *hi, median(ticks), cyc, miss);
    }
    std::printf("%7s %10s | marketable %zu of %zu\n", "", "", r1.marketable, orders);
  }
}
