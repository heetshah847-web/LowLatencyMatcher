// Engine latency per synthetic scenario (P38). Each scenario's stream is
// recorded once in closed loop, then replayed into a fresh engine with every
// request timed, so all scenarios see identical engine code and no generator
// work inside the timed region.
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "bench/histogram.hpp"
#include "bench/timer.hpp"
#include "ome/concurrency/thread_utils.hpp"
#include "ome/core/matching_engine.hpp"
#include "ome/sim/generator.hpp"

namespace {
using namespace ome;
using Clock = std::chrono::steady_clock;

struct CountingSink {
  std::uint64_t events = 0, fills = 0;
  template <class T>
  void on(const T&) {
    ++events;
    if constexpr (std::is_same_v<T, Fill>) ++fills;
  }
};

struct Recorded {
  std::vector<std::pair<Request, sim::Kind>> requests;
  std::size_t capacity;
};

Recorded record(sim::Scenario s, std::uint64_t count) {
  s.symbols = 4;
  RecordingSink sink;
  Recorded out{{}, std::size_t{s.max_live} + 1};
  MatchingEngine<RecordingSink> engine(sink, out.capacity);
  sim::Generator g(s, 42);
  out.requests.reserve(count);
  for (std::uint64_t i = 0; i < count; ++i) {
    const auto a = g.next();
    out.requests.emplace_back(a.request, a.kind);
    sink.events.clear();
    engine.process(a.request);
    for (const auto& e : sink.events) g.observe(e);
  }
  return out;
}

void row(const char* label, const Histogram& h) {
  if (!h.count()) return;
  std::printf("  %-8s %9llu %7llu %7llu %7llu %9llu\n", label,
              static_cast<unsigned long long>(h.count()),
              static_cast<unsigned long long>(h.percentile(50)),
              static_cast<unsigned long long>(h.percentile(99)),
              static_cast<unsigned long long>(h.percentile(99.9)),
              static_cast<unsigned long long>(h.max()));
}
}  // namespace

int main(int argc, char** argv) {
  std::uint64_t count = 1'000'000;
  if (argc > 1) {
    const std::string_view arg(argv[1]);
    auto r = std::from_chars(arg.data(), arg.data() + arg.size(), count);
    if (argc > 2 || r.ec != std::errc{} || r.ptr != arg.data() + arg.size() || !count) {
      std::fprintf(stderr, "usage: ome_sim_latency [positive count]\n");
      return 2;
    }
  }
  const bool pinned = pin_thread(0);
  bench::Timer timer;
  std::printf("clock=%s pinned=%d requests per scenario=%llu, 4 symbols, seed 42\n",
              timer.name(), pinned, static_cast<unsigned long long>(count));
  for (const auto& scenario : sim::kPresets) {
    const auto stream = record(scenario, count);
    std::array<Histogram, 5> h{};  // All, then one per Kind.
    CountingSink sink;
    double seconds = 0;
    std::size_t levels = 0, resting = 0;
    // Run 0 warms caches and the page tables; run 1 is measured.
    for (int run = 0; run < 2; ++run) {
      CountingSink fresh;
      MatchingEngine<CountingSink> engine(fresh, stream.capacity);
      const auto start = Clock::now();
      for (const auto& [request, kind] : stream.requests) {
        const auto first = timer.read();
        engine.process(request);
        const auto ns = timer.nanoseconds(timer.read() - first);
        if (run == 0) continue;
        h[0].add(ns);
        h[1 + static_cast<int>(kind)].add(ns);
      }
      seconds = std::chrono::duration<double>(Clock::now() - start).count();
      if (!engine.valid()) return 1;
      sink = fresh;
      std::set<std::pair<Symbol, Price>> prices;
      const auto book = engine.snapshot();
      for (const auto& r : book) prices.emplace(r.order.symbol, r.order.price);
      levels = prices.size();
      resting = book.size();
    }
    std::printf(
        "%.*s: %.0f requests/s, %.2f fills/request, %zu resting on %zu levels at the end\n",
        int(scenario.name.size()), scenario.name.data(), count / seconds,
        double(sink.fills) / count, resting, levels);
    std::printf("  %-8s %9s %7s %7s %7s %9s  (ns)\n", "kind", "count", "p50", "p99", "p99.9",
                "max");
    row("all", h[0]);
    row("add", h[1]);
    row("cancel", h[2]);
    row("modify", h[3]);
    row("sweep", h[4]);
  }
}
