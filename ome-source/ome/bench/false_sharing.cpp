// P22 false-sharing lab: does it matter whether the SPSC producer and
// consumer cursors share a cache line?
//
// The queue algorithm, memory orders, payload, capacity and thread placement
// are fixed; only spsc_layout changes. Repetitions interleave the layouts so
// that background load drifts across all of them equally. Each figure is the
// median over repetitions, with the minimum and maximum beside it.
//
//   ome_false_sharing [messages] [repetitions] [producer_cpu] [consumer_cpu] [capacity]
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <type_traits>
#include <vector>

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
}
