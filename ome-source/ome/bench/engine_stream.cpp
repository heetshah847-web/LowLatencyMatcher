// P27 engine stream: one executable that both trains and evaluates
// profile-guided builds. GCC keeps profiles per translation unit, so the
// training run must execute this same program; only its input differs.
//
//   ome_engine_stream MIX SEED [REQUESTS] [REPETITIONS] [CPU]
//
// MIX "blocks": the project's baseline flow (14 resting adds, five cancels,
//   one nine-maker market sweep per block) over four symbols.
// MIX "random": an irregular mix over eight symbols: limits that rest or
//   cross, IOC, FOK, market orders, modifies and cancels of live or stale IDs.
//
// Requests are generated before timing. Each repetition replays the whole
// stream into a fresh engine twice: once untimed per request (throughput),
// once with RDTSCP around every request (latency histogram). Where the
// kernel exposes a PMU, the throughput pass also counts this thread's cycles,
// instructions and branch misses, which shared-host noise disturbs far less
// than wall time. The event
// digest must be identical across compilers and flags.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <string_view>
#include <type_traits>
#include <vector>

#include "bench/flow.hpp"
#include "bench/histogram.hpp"
#include "bench/perf_counters.hpp"
#include "bench/timer.hpp"
#include "ome/concurrency/thread_utils.hpp"
#include "ome/core/matching_engine.hpp"

namespace {
using namespace ome;
using Clock = std::chrono::steady_clock;

std::vector<Request> blocks(std::uint64_t seed, std::size_t n) {
  bench::Flow flow(seed, 4);
  std::vector<Request> v(n);
  for (auto& r : v) r = flow.next();
  return v;
}

std::vector<Request> random_mix(std::uint64_t seed, std::size_t n) {
  struct Live {
    OrderId id;
    Symbol symbol;
    Account account;
  };
  std::mt19937_64 rng(seed);
  std::vector<Live> live;
  std::vector<Request> v;
  v.reserve(n);
  OrderId next_id = 0;
  auto pick = [&](std::size_t bound) { return static_cast<std::size_t>(rng() % bound); };
  auto take_live = [&] {
    const auto i = pick(live.size());
    const auto l = live[i];
    live[i] = live.back();
    live.pop_back();
    return l;
  };
  while (v.size() < n) {
    const auto roll = pick(100);
    const auto symbol = static_cast<Symbol>(1 + pick(8));
    const auto account = static_cast<Account>(1 + pick(16));
    const auto side = rng() & 1 ? Side::Buy : Side::Sell;
    const Price mid = 1000 + static_cast<Price>(symbol) * 50;
    const Price passive = side == Side::Buy ? mid - 1 - static_cast<Price>(pick(40))
                                            : mid + 1 + static_cast<Price>(pick(40));
    const Price aggressive = side == Side::Buy ? mid + static_cast<Price>(pick(20))
                                               : mid - static_cast<Price>(pick(20));
    const auto qty = static_cast<Quantity>(1 + pick(20));
    if ((roll < 22 || live.size() > 6000) && !live.empty()) {
      const auto l = take_live();
      v.push_back(CancelOrder{l.id, l.symbol, l.account});
    } else if (roll < 32 && !live.empty()) {
      const auto& l = live[pick(live.size())];
      const Price price = mid + static_cast<Price>(pick(81)) - 40;
      v.push_back(ModifyOrder{l.id, l.symbol, price, qty, l.account});
    } else if (roll < 80) {
      const bool cross = pick(5) == 0;
      v.push_back(NewOrder{++next_id, symbol, side, OrderType::Limit, TimeInForce::GTC,
                           cross ? aggressive : passive, qty, account});
      live.push_back({next_id, symbol, account});
    } else if (roll < 88) {
      v.push_back(NewOrder{++next_id, symbol, side, OrderType::Limit, TimeInForce::IOC,
                           aggressive, qty * 3, account});
    } else if (roll < 94) {
      v.push_back(NewOrder{++next_id, symbol, side, OrderType::Limit, TimeInForce::FOK,
                           aggressive, qty * 2, account});
    } else {
      v.push_back(NewOrder{++next_id, symbol, side, OrderType::Market, TimeInForce::IOC, 0,
                           qty * 4, account});
    }
  }
  return v;
}

// Counts events by kind and mixes their order into one value, so two builds
// that disagree on any event sequence print different digests.
struct DigestSink {
  template <class T>
  void on(const T& e) {
    ++events;
    constexpr std::uint64_t kind = std::is_same_v<T, Accepted>    ? 1
                                   : std::is_same_v<T, Rejected>  ? 2
                                   : std::is_same_v<T, Fill>      ? 3
                                   : std::is_same_v<T, Cancelled> ? 4
                                   : std::is_same_v<T, Modified>  ? 5
                                                                  : 6;
    mix(kind);
    if constexpr (std::is_same_v<T, Fill>) {
      ++fills;
      mix(e.maker * 31 + e.taker + e.qty);
    } else if constexpr (std::is_same_v<T, Rejected>) {
      ++rejects;
    } else if constexpr (std::is_same_v<T, BookUpdate>) {
      mix(static_cast<std::uint64_t>(e.price) ^ (e.total << 20));
    }
  }
  void mix(std::uint64_t x) { digest = (digest ^ x) * 0x100000001b3ULL; }
  std::uint64_t events = 0, fills = 0, rejects = 0, digest = 0xcbf29ce484222325ULL;
};

struct Run {
  double mreq_per_s, cycles, instructions, misses;
  std::uint64_t p50, p90, p99, p999;
};

Run replay(const std::vector<Request>& requests, const bench::Timer& timer,
           bench::PerfCounters& pmu, DigestSink& check) {
  Run run{};
  {
    DigestSink sink;
    auto engine = std::make_unique<MatchingEngine<DigestSink>>(sink, 65536);
    pmu.start();
    const auto start = Clock::now();
    for (const auto& r : requests) engine->process(r);
    const auto us = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
    const auto hw = pmu.stop();
    const auto n = static_cast<double>(requests.size());
    run.mreq_per_s = n / us;
    run.cycles = hw[bench::PerfCounters::kCycles] / n;
    run.instructions = hw[bench::PerfCounters::kInstructions] / n;
    run.misses = hw[bench::PerfCounters::kBranchMisses] / n;
    if (!engine->valid()) std::exit(1);
    check = sink;
  }
  DigestSink sink;
  auto engine = std::make_unique<MatchingEngine<DigestSink>>(sink, 65536);
  auto hist = std::make_unique<Histogram>();
  for (const auto& r : requests) {
    const auto t0 = timer.read();
    engine->process(r);
    hist->add(timer.nanoseconds(timer.read() - t0));
  }
  if (sink.digest != check.digest) std::exit(1);
  run.p50 = hist->percentile(50);
  run.p90 = hist->percentile(90);
  run.p99 = hist->percentile(99);
  run.p999 = hist->percentile(99.9);
  return run;
}

template <typename T, typename F>
double median_of(const std::vector<T>& v, F f) {
  std::vector<double> x;
  for (const auto& e : v) x.push_back(static_cast<double>(f(e)));
  std::sort(x.begin(), x.end());
  return x[x.size() / 2];
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: ome_engine_stream blocks|random SEED [REQUESTS] [REPETITIONS] [CPU]\n");
    return 2;
  }
  const std::string_view mix = argv[1];
  const std::uint64_t seed = std::strtoull(argv[2], nullptr, 10);
  const std::size_t n = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 2'000'000;
  const unsigned reps = argc > 4 ? static_cast<unsigned>(std::strtoul(argv[4], nullptr, 10)) : 5;
  if ((mix != "blocks" && mix != "random") || n == 0 || reps == 0) return 2;
  const unsigned cpu = argc > 5 ? static_cast<unsigned>(std::strtoul(argv[5], nullptr, 10)) : 2;
  const bool pinned = pin_thread(cpu);
  const bench::Timer timer;
  const auto requests = mix == "blocks" ? blocks(seed, n) : random_mix(seed, n);
  bench::PerfCounters pmu;
  std::vector<Run> runs;
  DigestSink check;
  for (unsigned r = 0; r < reps; ++r) runs.push_back(replay(requests, timer, pmu, check));
  std::printf("mix=%s seed=%llu requests=%zu reps=%u cpu=%u pinned=%d events=%llu fills=%llu "
              "rejects=%llu digest=%016llx\n",
              argv[1], static_cast<unsigned long long>(seed), n, reps, cpu, pinned,
              static_cast<unsigned long long>(check.events),
              static_cast<unsigned long long>(check.fills),
              static_cast<unsigned long long>(check.rejects),
              static_cast<unsigned long long>(check.digest));
  const auto [lo, hi] = std::minmax_element(runs.begin(), runs.end(), [](auto& a, auto& b) {
    return a.mreq_per_s < b.mreq_per_s;
  });
  std::printf("throughput Mreq/s median %.2f min %.2f max %.2f | latency ns p50 %.0f p90 %.0f "
              "p99 %.0f p99.9 %.0f (medians, %s)\n",
              median_of(runs, [](const Run& x) { return x.mreq_per_s; }), lo->mreq_per_s,
              hi->mreq_per_s, median_of(runs, [](const Run& x) { return x.p50; }),
              median_of(runs, [](const Run& x) { return x.p90; }),
              median_of(runs, [](const Run& x) { return x.p99; }),
              median_of(runs, [](const Run& x) { return x.p999; }), timer.name());
  if (pmu.available()) {
    std::printf("per request (throughput pass, medians): cycles %.1f instructions %.1f "
                "branch-misses %.3f\n",
                median_of(runs, [](const Run& x) { return x.cycles; }),
                median_of(runs, [](const Run& x) { return x.instructions; }),
                median_of(runs, [](const Run& x) { return x.misses; }));
  }
}
