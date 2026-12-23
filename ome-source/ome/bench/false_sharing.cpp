// P22 false-sharing lab: does it matter whether the SPSC producer and
// consumer cursors share a cache line?
//
// The queue algorithm, memory orders, payload, capacity and thread placement
// are fixed; only spsc_layout changes. Repetitions interleave the layouts so
// that background load drifts across all of them equally. Each figure is the
// median over repetitions, with the minimum and maximum beside it.
//
// 1. memory: object size of each layout
// 2. throughput: a streaming producer, queue mostly non-empty
// 3. handoff latency: ping-pong over two queues of the same layout, so each
//    message crosses while the other side is spinning on it
// 4. control: no queue at all, two threads each bumping a private counter
//    8, 64 or 128 bytes away from the other's, to size the raw effect
//
//   ome_false_sharing [messages] [repetitions] [producer_cpu] [consumer_cpu] [capacity]
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <thread>
#include <type_traits>
#include <vector>

#include "bench/histogram.hpp"
#include "bench/timer.hpp"
#include "ome/concurrency/spsc_queue.hpp"
#include "ome/concurrency/thread_utils.hpp"

namespace {
using Clock = std::chrono::steady_clock;
using Packed = ome::spsc_layout::Packed;
using Line64 = ome::spsc_layout::Line64;
using Line128 = ome::spsc_layout::Line128;

struct Config {
  std::uint64_t messages = 20'000'000;
  unsigned repetitions = 11;
  unsigned producer_cpu = 2;
  unsigned consumer_cpu = 4;
  std::size_t capacity = 1024;
};

template <typename Layout>
constexpr const char* layout_name() {
  if constexpr (std::is_same_v<Layout, Packed>) return "packed";
  if constexpr (std::is_same_v<Layout, Line64>) return "line64";
  return "line128";
}

// Start every queue on a 128-byte boundary so the packed layout cannot
// straddle two lines by accident and the padded layouts see the same offsets.
template <typename Layout>
struct alignas(128) Holder {
  explicit Holder(std::size_t capacity) : q(capacity) {}
  ome::SpscQueue<std::uint64_t, Layout> q;
};

struct Summary {
  double median, min, max;
};
Summary summarize(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return {v[v.size() / 2], v.front(), v.back()};
}

// Streams `messages` sequence numbers producer -> consumer and returns
// million messages per second, timed from release of both threads to the
// consumer's last pop. The consumer checks order so the loop cannot be elided.
template <typename Layout>
double stream_once(const Config& cfg) {
  auto holder = std::make_unique<Holder<Layout>>(cfg.capacity);
  auto& q = holder->q;
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  std::uint64_t errors = 0;
  std::thread producer([&] {
    ome::pin_thread(cfg.producer_cpu);
    ready.fetch_add(1);
    while (!go.load(std::memory_order_acquire)) ome::spin_pause();
    for (std::uint64_t i = 1; i <= cfg.messages; ++i) {
      while (!q.push(i)) ome::spin_pause();
    }
  });
  Clock::time_point end;
  std::thread consumer([&] {
    ome::pin_thread(cfg.consumer_cpu);
    ready.fetch_add(1);
    while (!go.load(std::memory_order_acquire)) ome::spin_pause();
    std::uint64_t value = 0;
    for (std::uint64_t i = 1; i <= cfg.messages; ++i) {
      while (!q.pop(value)) ome::spin_pause();
      errors += value != i;
    }
    end = Clock::now();
  });
  while (ready.load() != 2) ome::spin_pause();
  const auto start = Clock::now();
  go.store(true, std::memory_order_release);
  producer.join();
  consumer.join();
  if (errors) {
    std::fprintf(stderr, "ordering error in %s\n", layout_name<Layout>());
    std::exit(1);
  }
  return cfg.messages / std::chrono::duration<double, std::micro>(end - start).count();
}

template <typename Layout>
void print_memory(const Config& cfg) {
  using Q = ome::SpscQueue<std::uint64_t, Layout>;
  std::printf("%-8s  object %4zu B  (cursor stride %3zu B)  slots %zu B\n", layout_name<Layout>(),
              sizeof(Q), Layout::align < 16 ? std::size_t{16} : Layout::align,
              cfg.capacity * sizeof(std::uint64_t));
}

void throughput(const Config& cfg) {
  std::vector<double> packed, line64, line128;
  stream_once<Line64>(cfg);  // warm up frequency and page tables
  for (unsigned r = 0; r < cfg.repetitions; ++r) {
    packed.push_back(stream_once<Packed>(cfg));
    line64.push_back(stream_once<Line64>(cfg));
    line128.push_back(stream_once<Line128>(cfg));
  }
  std::printf("\n# Throughput: %llu x u64, capacity %zu, %u repetitions (Mmsg/s)\n",
              static_cast<unsigned long long>(cfg.messages), cfg.capacity, cfg.repetitions);
  std::printf("%-8s %9s %9s %9s\n", "layout", "median", "min", "max");
  auto row = [](const char* name, const std::vector<double>& v) {
    const auto s = summarize(v);
    std::printf("%-8s %9.1f %9.1f %9.1f\n", name, s.median, s.min, s.max);
  };
  row("packed", packed);
  row("line64", line64);
  row("line128", line128);
}

struct Latency {
  std::uint64_t p50, p99, p999, max;
};

// One thread sends a sequence number on `ping` and spins for its echo on
// `pong`; the other echoes. The round trip is two one-way handoffs.
template <typename Layout>
Latency pingpong_once(const Config& cfg, const ome::bench::Timer& timer, std::uint64_t rounds) {
  constexpr std::uint64_t kWarmup = 20'000;
  auto ping = std::make_unique<Holder<Layout>>(cfg.capacity);
  auto pong = std::make_unique<Holder<Layout>>(cfg.capacity);
  auto hist = std::make_unique<ome::Histogram>();
  std::thread echo([&] {
    ome::pin_thread(cfg.consumer_cpu);
    std::uint64_t v = 0;
    for (std::uint64_t i = 0; i < kWarmup + rounds; ++i) {
      while (!ping->q.pop(v)) ome::spin_pause();
      while (!pong->q.push(v)) ome::spin_pause();
    }
  });
  std::thread initiator([&] {
    ome::pin_thread(cfg.producer_cpu);
    std::uint64_t v = 0;
    for (std::uint64_t i = 0; i < kWarmup + rounds; ++i) {
      const auto t0 = timer.read();
      while (!ping->q.push(i)) ome::spin_pause();
      while (!pong->q.pop(v)) ome::spin_pause();
      const auto t1 = timer.read();
      if (v != i) std::exit(1);
      if (i >= kWarmup) hist->add(timer.nanoseconds(t1 - t0));
    }
  });
  echo.join();
  initiator.join();
  return {hist->percentile(50), hist->percentile(99), hist->percentile(99.9), hist->max()};
}

void latency(const Config& cfg) {
  const ome::bench::Timer timer;
  const std::uint64_t rounds = std::max<std::uint64_t>(cfg.messages / 20, 1000);
  std::vector<Latency> results[3];
  pingpong_once<Line64>(cfg, timer, rounds);
  for (unsigned r = 0; r < cfg.repetitions; ++r) {
    results[0].push_back(pingpong_once<Packed>(cfg, timer, rounds));
    results[1].push_back(pingpong_once<Line64>(cfg, timer, rounds));
    results[2].push_back(pingpong_once<Line128>(cfg, timer, rounds));
  }
  std::vector<double> floor;
  for (int i = 0; i < 1000; ++i) {
    const auto a = timer.read();
    floor.push_back(static_cast<double>(timer.nanoseconds(timer.read() - a)));
  }
  std::printf("\n# Handoff latency: ping-pong, %llu round trips x %u repetitions, %s, "
              "timer floor %.0f ns (ns)\n",
              static_cast<unsigned long long>(rounds), cfg.repetitions, timer.name(),
              summarize(floor).median);
  std::printf("%-8s %9s %9s %9s %9s %9s %11s\n", "layout", "rtt p50", "p50 min", "p50 max",
              "rtt p99", "p99.9", "one-way p50");
  const char* names[] = {"packed", "line64", "line128"};
  for (int l = 0; l < 3; ++l) {
    std::vector<double> p50, p99, p999;
    for (const auto& x : results[l]) {
      p50.push_back(static_cast<double>(x.p50));
      p99.push_back(static_cast<double>(x.p99));
      p999.push_back(static_cast<double>(x.p999));
    }
    const auto s = summarize(p50);
    std::printf("%-8s %9.0f %9.0f %9.0f %9.0f %9.0f %11.0f\n", names[l], s.median, s.min, s.max,
                summarize(p99).median, summarize(p999).median, s.median / 2);
  }
}

// Each thread owns one counter and nobody reads the other's, so any slowdown
// at 8 bytes apart is pure line ping-pong.
double counters_once(const Config& cfg, std::size_t distance, std::uint64_t iterations) {
  struct alignas(256) Cells {
    std::atomic<std::uint64_t> words[32];
  };
  auto cells = std::make_unique<Cells>();
  for (auto& w : cells->words) w.store(0);
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  auto bump = [&](unsigned cpu, std::atomic<std::uint64_t>& c) {
    ome::pin_thread(cpu);
    ready.fetch_add(1);
    while (!go.load(std::memory_order_acquire)) ome::spin_pause();
    for (std::uint64_t i = 0; i < iterations; ++i) {
      c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
  };
  std::thread a(bump, cfg.producer_cpu, std::ref(cells->words[0]));
  std::thread b(bump, cfg.consumer_cpu, std::ref(cells->words[distance / 8]));
  while (ready.load() != 2) ome::spin_pause();
  const auto start = Clock::now();
  go.store(true, std::memory_order_release);
  a.join();
  b.join();
  const auto ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
  if (cells->words[0].load() != iterations) std::exit(1);
  return ns / iterations;
}

void counters(const Config& cfg) {
  const std::uint64_t iterations = cfg.messages;
  const std::size_t distances[] = {8, 64, 128};
  std::vector<double> results[3];
  counters_once(cfg, 128, iterations / 10);
  for (unsigned r = 0; r < cfg.repetitions; ++r) {
    for (int d = 0; d < 3; ++d) results[d].push_back(counters_once(cfg, distances[d], iterations));
  }
  std::printf("\n# Control: two private counters, %llu increments each (ns/increment)\n",
              static_cast<unsigned long long>(iterations));
  std::printf("%-8s %9s %9s %9s\n", "apart", "median", "min", "max");
  for (int d = 0; d < 3; ++d) {
    const auto s = summarize(results[d]);
    std::printf("%5zu B  %9.2f %9.2f %9.2f\n", distances[d], s.median, s.min, s.max);
  }
}

unsigned parse(char* arg, unsigned fallback) {
  return arg ? static_cast<unsigned>(std::strtoul(arg, nullptr, 10)) : fallback;
}
}  // namespace

int main(int argc, char** argv) {
  Config cfg;
  if (argc > 1) cfg.messages = std::strtoull(argv[1], nullptr, 10);
  cfg.repetitions = std::max(1U, parse(argc > 2 ? argv[2] : nullptr, cfg.repetitions));
  cfg.producer_cpu = parse(argc > 3 ? argv[3] : nullptr, cfg.producer_cpu);
  cfg.consumer_cpu = parse(argc > 4 ? argv[4] : nullptr, cfg.consumer_cpu);
  cfg.capacity = parse(argc > 5 ? argv[5] : nullptr, static_cast<unsigned>(cfg.capacity));
  std::printf("P22 false sharing: producer CPU %u, consumer CPU %u, hardware threads %u\n",
              cfg.producer_cpu, cfg.consumer_cpu, std::thread::hardware_concurrency());
  std::printf("\n# Memory per queue (u64 payload)\n");
  print_memory<Packed>(cfg);
  print_memory<Line64>(cfg);
  print_memory<Line128>(cfg);
  throughput(cfg);
  latency(cfg);
  counters(cfg);
}
