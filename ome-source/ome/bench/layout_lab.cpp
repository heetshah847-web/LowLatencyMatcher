// P19 memory-layout lab: the same FIFO book over AoS, SoA and hot/cold
// order storage, at several depths and two allocation histories.
//
// sequential: each level's orders sit in consecutive slots (a fresh book
//             filled one price at a time)
// scattered:  the sequential book after `depth` random cancel+add pairs, so
//             LIFO slot reuse spreads each FIFO queue across memory
//
// Per round the book is rebuilt (untimed), then three timed batches run:
// K cancels of random live orders, K adds at random ticks, and S sweeps that
// each fill exactly 64 makers. Hardware counters cover each batch when
// perf_event_open allows them.
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "bench/cache_counters.hpp"
#include "bench/timer.hpp"
#include "ome/concurrency/thread_utils.hpp"
#include "ome/memory/order_layouts.hpp"

namespace {
using namespace ome::layout;
using ome::bench::CacheCounters;
using ome::bench::Timer;

constexpr std::uint32_t kLevels = 1024;
constexpr ome::Price kBase = 1000;
constexpr ome::Quantity kQty = 10;
constexpr std::uint32_t kMakersPerSweep = 64;
volatile std::uint64_t g_sink = 0;

struct Lab {
  int rounds;
  std::uint64_t seed;
  Timer timer;
  CacheCounters perf;
};

OrderRecord make(ome::OrderId id, std::uint32_t tick) {
  OrderRecord r;
  r.id = id;
  r.price = kBase + tick;
  r.qty = kQty;
  r.account = static_cast<ome::Account>(id % 64);
  r.seq = id;
  r.timestamp = id * 1000;
  r.symbol = 1;
  r.original_qty = kQty;
  r.side = ome::Side::Sell;
  return r;
}

using Counts = std::array<std::uint64_t, CacheCounters::kEvents>;
struct OpStats {
  std::vector<double> ns_per_op;  // one value per round
  Counts counts{};
  std::uint64_t ops = 0;
  [[nodiscard]] double best() const {
    return *std::min_element(ns_per_op.begin(), ns_per_op.end());
  }
};

template <class F>
void timed(Lab& lab, OpStats& stats, std::uint64_t ops, F&& body) {
  lab.perf.start();
  const auto a = lab.timer.read();
  body();
  const auto b = lab.timer.read();
  lab.perf.stop(stats.counts);
  stats.ns_per_op.push_back(static_cast<double>(lab.timer.nanoseconds(b - a)) /
                            static_cast<double>(ops));
  stats.ops += ops;
}

struct Cell {
  OpStats add, cancel, sweep;
};

template <class Store>
Cell measure(Lab& lab, std::size_t depth, bool scattered) {
  Cell cell;
  const std::size_t k = std::min<std::size_t>(depth / 4, 16384);
  const std::size_t sweeps = std::min<std::size_t>(64, depth / 2 / kMakersPerSweep);
  std::mt19937_64 rng(lab.seed + depth);
  for (int round = 0; round < lab.rounds; ++round) {
    Book<Store> book(depth, kLevels, kBase);
    std::vector<Slot> slots;
    slots.reserve(depth);
    ome::OrderId id = 1;
    for (std::uint32_t tick = 0; tick < kLevels; ++tick)
      for (std::size_t i = 0; i < depth / kLevels; ++i)
        slots.push_back(book.add(make(id++, tick)));
    if (scattered)
      for (std::size_t i = 0; i < depth; ++i) {
        auto& victim = slots[rng() % slots.size()];
        book.cancel(victim);
        victim = book.add(make(id++, static_cast<std::uint32_t>(rng() % kLevels)));
      }
    // Pick K distinct victims and K add ticks before timing.
    for (std::size_t i = 0; i < k; ++i)
      std::swap(slots[i], slots[i + rng() % (slots.size() - i)]);
    std::vector<std::uint32_t> ticks(k);
    for (auto& t : ticks) t = static_cast<std::uint32_t>(rng() % kLevels);

    timed(lab, cell.cancel, k, [&] {
      for (std::size_t i = 0; i < k; ++i) book.cancel(slots[i]);
    });
    timed(lab, cell.add, k, [&] {
      for (std::size_t i = 0; i < k; ++i)
        slots[i] = book.add(make(id++, ticks[i]));
    });
    std::uint64_t makers = 0, self = 0;
    timed(lab, cell.sweep, sweeps * kMakersPerSweep, [&] {
      for (std::size_t s = 0; s < sweeps; ++s)
        book.sweep(kQty * kMakersPerSweep, [&](ome::OrderId maker, ome::Account a, ome::Quantity) {
          ++makers;
          self += (a == 7) + (maker & 1);
        });
    });
    if (makers != sweeps * kMakersPerSweep || !book.valid())
      throw std::logic_error("layout lab: book state diverged");
    g_sink = g_sink + self;
  }
  return cell;
}

std::string per_op(const Lab& lab, const OpStats& s, CacheCounters::Event e) {
  if (!lab.perf.available(e) || !s.ops) return "n/a";
  std::ostringstream out;
  out << std::fixed << std::setprecision(2)
      << static_cast<double>(s.counts[e]) / static_cast<double>(s.ops);
  return out.str();
}

template <class Store>
void row(Lab& lab, std::size_t depth, bool scattered) {
  auto c = measure<Store>(lab, depth, scattered);
  std::cout << std::left << std::setw(10) << Store::kName << std::right << std::setw(9) << depth
            << std::setw(12) << (scattered ? "scattered" : "sequential");
  for (OpStats* s : {&c.add, &c.cancel, &c.sweep}) {
    const double ipc =
        lab.perf.available(CacheCounters::Cycles) && s->counts[CacheCounters::Cycles]
            ? static_cast<double>(s->counts[CacheCounters::Instructions]) /
                  static_cast<double>(s->counts[CacheCounters::Cycles])
            : 0;
    std::cout << std::fixed << std::setprecision(1) << std::setw(9) << s->best() << std::setw(7)
              << per_op(lab, *s, CacheCounters::L1dMisses) << std::setw(7)
              << per_op(lab, *s, CacheCounters::LlcMisses) << std::setw(6) << std::setprecision(2)
              << ipc;
  }
  std::cout << '\n';
}

std::uint64_t parse(std::string_view arg) {
  std::uint64_t n{};
  const auto* end = arg.data() + arg.size();
  const auto result = std::from_chars(arg.data(), end, n);
  if (result.ec != std::errc{} || result.ptr != end || !n)
    throw std::invalid_argument("usage: ome_layout_lab [rounds] [seed]");
  return n;
}
}  // namespace

int main(int argc, char** argv) try {
  if (argc > 3) throw std::invalid_argument("usage: ome_layout_lab [rounds] [seed]");
  const char* cpu_env = std::getenv("OME_LAB_CPU");
  const unsigned cpu = cpu_env ? static_cast<unsigned>(std::atoi(cpu_env)) : 0;
  const bool pinned = ome::pin_thread(cpu);
  Lab lab{argc > 1 ? static_cast<int>(parse(argv[1])) : 9, argc > 2 ? parse(argv[2]) : 42, {}, {}};
  std::cout << "P19 layout lab clock=" << lab.timer.name() << " pinned=" << std::boolalpha
            << pinned << " cpu=" << cpu << " rounds=" << lab.rounds << " seed=" << lab.seed
            << " levels=" << kLevels << " makers/sweep=" << kMakersPerSweep << "\ncounters:";
  for (int e = 0; e < CacheCounters::kEvents; ++e)
    std::cout << ' ' << lab.perf.name(static_cast<CacheCounters::Event>(e)) << '='
              << (lab.perf.available(static_cast<CacheCounters::Event>(e)) ? "yes" : "unavailable");
  std::cout << "\nbytes per order slot: AoS " << AosStore::bytes_per_slot() << ", SoA "
            << SoaStore::bytes_per_slot() << ", hot/cold " << HotColdStore::bytes_per_slot()
            << " (32 hot + 32 cold); plus " << sizeof(Level) * kLevels
            << " bytes of levels and 4 bytes of free list per slot\n"
            << "ns: fastest round per op (sweep: per maker filled), the round least disturbed "
               "by other load.\nL1: L1d read misses per op. miss: last-level or generic cache "
               "misses per "
               "op. ipc: instructions per cycle.\n\n"
            << std::left << std::setw(10) << "layout" << std::right << std::setw(9) << "depth"
            << std::setw(12) << "slots" << std::setw(9) << "add.ns" << std::setw(7) << "L1"
            << std::setw(7) << "miss" << std::setw(6) << "ipc" << std::setw(9) << "cxl.ns"
            << std::setw(7) << "L1" << std::setw(7) << "miss" << std::setw(6) << "ipc"
            << std::setw(9) << "swp.ns" << std::setw(7) << "L1" << std::setw(7) << "miss"
            << std::setw(6) << "ipc" << '\n';
  for (std::size_t depth : {1024U, 16384U, 131072U, 1048576U})
    for (bool scattered : {false, true}) {
      row<AosStore>(lab, depth, scattered);
      row<SoaStore>(lab, depth, scattered);
      row<HotColdStore>(lab, depth, scattered);
    }
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
