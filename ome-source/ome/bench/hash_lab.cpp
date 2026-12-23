// P21 hash-table lab: how the order-ID hash and the table design shape the
// cost of cancelling orders as the book gets deeper.
//
// Each cell fills a table with `live` IDs, then erases them all in insertion
// or seeded random order. Three passes over identical sequences:
//   1. instrumented: probe cost per erase (buckets, groups or chain length)
//   2. batch: untimed loop, median ns/erase across rounds (no timer overhead)
//   3. per-op: RDTSCP around each insert and erase into a histogram
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bench/histogram.hpp"
#include "bench/timer.hpp"
#include "ome/concurrency/thread_utils.hpp"
#include "ome/core/order_book.hpp"
#include "ome/memory/flat_hash_map.hpp"
#include "ome/memory/robin_hood_map.hpp"
#include "ome/memory/swiss_map.hpp"

namespace {
using Key = std::uint64_t;
using Value = std::uint64_t;
using ome::bench::Timer;
using Production = ome::detail::OrderIdHash;
struct Identity {
  std::size_t operator()(Key k) const noexcept { return k; }
};

// Node-based reference. Cost is the length of the key's bucket chain.
struct StdMap {
  explicit StdMap(std::size_t n, unsigned = 0) { map.reserve(n); }
  bool insert(Key k, Value v) { return map.emplace(k, v).second; }
  bool erase(Key k) { return map.erase(k) != 0; }
  [[nodiscard]] std::size_t erase_cost(Key k) const { return map.bucket_size(map.bucket(k)); }
  std::unordered_map<Key, Value> map;
};

enum class Ids { Sequential, Tagged, Random };
const char* name(Ids ids) {
  switch (ids) {
    case Ids::Sequential:
      return "sequential";
    case Ids::Tagged:
      return "tagged";
    case Ids::Random:
      return "random";
  }
  return "?";
}

// Sequential: a single gateway counter. Tagged: the counter shifted left by
// eight with a constant gateway number in the low byte, a common way to make
// IDs unique across gateways. Random: distinct 64-bit values.
std::vector<Key> make_ids(Ids ids, std::size_t n, std::uint64_t seed) {
  std::vector<Key> keys(n);
  constexpr Key kBase = 1'000'000;
  if (ids == Ids::Random) {
    std::mt19937_64 rng(seed);
    std::unordered_set<Key> seen;
    for (auto& k : keys) {
      do k = rng();
      while (!k || !seen.insert(k).second);
    }
    return keys;
  }
  for (std::size_t i = 0; i < n; ++i)
    keys[i] = ids == Ids::Sequential ? kBase + i : ((kBase + i) << 8) | 7;
  return keys;
}

struct Cell {
  ome::Histogram erase, insert;
  double batch_ns = 0;
  double mean_cost = 0;
  std::size_t max_cost = 0;
};

volatile std::uint64_t g_sink = 0;

template <class Map>
Cell measure(Map& map, const std::vector<Key>& keys, const std::vector<std::uint32_t>& order,
             std::size_t rounds, const Timer& timer) {
  Cell cell;
  auto fill = [&] {
    for (auto k : keys)
      if (!map.insert(k, k)) std::abort();
  };
  fill();
  std::uint64_t total = 0;
  for (auto i : order) {
    const auto cost = map.erase_cost(keys[i]);
    total += cost;
    cell.max_cost = std::max(cell.max_cost, cost);
    if (!map.erase(keys[i])) std::abort();
  }
  cell.mean_cost = static_cast<double>(total) / static_cast<double>(order.size());

  std::vector<double> per_round;
  for (std::size_t r = 0; r < rounds; ++r) {
    fill();
    std::uint64_t ok = 0;
    const auto start = timer.read();
    for (auto i : order) ok += map.erase(keys[i]);
    const auto elapsed = timer.nanoseconds(timer.read() - start);
    g_sink = g_sink + ok;
    per_round.push_back(static_cast<double>(elapsed) / static_cast<double>(order.size()));
  }
  const auto middle = per_round.begin() + static_cast<std::ptrdiff_t>(per_round.size() / 2);
  std::nth_element(per_round.begin(), middle, per_round.end());
  cell.batch_ns = *middle;

  for (std::size_t r = 0; r < rounds; ++r) {
    for (auto k : keys) {
      const auto a = timer.read();
      const bool ok = map.insert(k, k);
      const auto b = timer.read();
      if (!ok) std::abort();
      cell.insert.add(timer.nanoseconds(b - a));
    }
    for (auto i : order) {
      const auto a = timer.read();
      const bool ok = map.erase(keys[i]);
      const auto b = timer.read();
      if (!ok) std::abort();
      cell.erase.add(timer.nanoseconds(b - a));
    }
  }
  return cell;
}

void header(std::string_view first) {
  std::cout << std::left << std::setw(26) << first << std::setw(11) << "ids" << std::setw(7)
            << "order" << std::right << std::setw(6) << "live" << std::setw(8) << "e.p50"
            << std::setw(8) << "e.p99" << std::setw(9) << "e.max" << std::setw(8) << "batch"
            << std::setw(8) << "probe" << std::setw(7) << "pmax" << std::setw(8) << "i.p99"
            << std::setw(9) << "i.max" << '\n';
}
void print(std::string_view label, Ids ids, bool random_order, std::size_t live,
           const Cell& c) {
  std::cout << std::left << std::setw(26) << label << std::setw(11) << name(ids)
            << std::setw(7) << (random_order ? "random" : "fifo") << std::right << std::setw(6)
            << live << std::setw(8) << c.erase.percentile(50) << std::setw(8)
            << c.erase.percentile(99) << std::setw(9) << c.erase.max() << std::setw(8)
            << std::fixed << std::setprecision(1) << c.batch_ns << std::setw(8)
            << std::setprecision(2) << c.mean_cost << std::setw(7) << c.max_cost
            << std::setw(8) << c.insert.percentile(99) << std::setw(9) << c.insert.max()
            << '\n';
}

struct Lab {
  std::size_t samples;
  std::uint64_t seed;
  Timer timer;

  template <class Map>
  void cell(std::string_view label, std::size_t capacity, unsigned load, Ids ids,
            std::size_t live, bool random_order) {
    const auto keys = make_ids(ids, live, seed);
    std::vector<std::uint32_t> order(live);
    std::iota(order.begin(), order.end(), 0U);
    if (random_order) std::shuffle(order.begin(), order.end(), std::mt19937_64(seed + live));
    const auto rounds = std::max<std::size_t>(3, samples / live);
    if constexpr (std::is_constructible_v<Map, std::size_t, unsigned>) {
      Map map(capacity, load);
      print(label, ids, random_order, live, measure(map, keys, order, rounds, timer));
    } else {
      Map map(capacity);
      print(label, ids, random_order, live, measure(map, keys, order, rounds, timer));
    }
  }
};

std::uint64_t parse(std::string_view arg) {
  std::uint64_t n{};
  const auto* end = arg.data() + arg.size();
  const auto result = std::from_chars(arg.data(), end, n);
  if (result.ec != std::errc{} || result.ptr != end || !n)
    throw std::invalid_argument("usage: ome_hash_lab [samples per cell] [seed]");
  return n;
}
}  // namespace

int main(int argc, char** argv) try {
  if (argc > 3) throw std::invalid_argument("usage: ome_hash_lab [samples per cell] [seed]");
  const bool pinned = ome::pin_thread(0);
  Lab lab{argc > 1 ? parse(argv[1]) : 200000, argc > 2 ? parse(argv[2]) : 42, {}};
  ome::Histogram floor;
  for (int i = 0; i < 200000; ++i) {
    const auto a = lab.timer.read();
    floor.add(lab.timer.nanoseconds(lab.timer.read() - a));
  }
  constexpr std::size_t kCapacity = 16384;
  std::cout << "P21 hash lab clock=" << lab.timer.name() << " pinned=" << std::boolalpha
            << pinned << " timer_floor_p50=" << floor.percentile(50)
            << "ns capacity=" << kCapacity << " samples/cell>=" << lab.samples
            << " seed=" << lab.seed << "\n"
            << "e.* erase ns and i.* insert ns include the timer floor; batch is untimed "
               "ns/erase.\nprobe: buckets read (linear, robin), 16-slot groups (swiss), "
               "chain length (std).\n\n";

  header("depth sweep (load<=50%)");
  for (auto ids : {Ids::Sequential, Ids::Tagged, Ids::Random})
    for (bool random_order : {false, true})
      for (std::size_t live : {64U, 1024U, 8192U, 16384U}) {
        using namespace ome;
        lab.cell<FlatHashMap<Key, Value, Production>>("linear/fibonacci", kCapacity, 50, ids,
                                                      live, random_order);
        lab.cell<FlatHashMap<Key, Value, Identity>>("linear/identity", kCapacity, 50, ids,
                                                    live, random_order);
        lab.cell<RobinHoodMap<Key, Value, Production>>("robin/fibonacci", kCapacity, 50, ids,
                                                       live, random_order);
        lab.cell<RobinHoodMap<Key, Value, Identity>>("robin/identity", kCapacity, 50, ids,
                                                     live, random_order);
        lab.cell<SwissMap<Key, Value, Production>>("swiss/fibonacci", kCapacity, 0, ids, live,
                                                   random_order);
        lab.cell<SwissMap<Key, Value, Identity>>("swiss/identity", kCapacity, 0, ids, live,
                                                 random_order);
        lab.cell<StdMap>("std::unordered_map", kCapacity, 0, ids, live, random_order);
      }

  std::cout << '\n';
  // Bucket counts round up to a power of two, so hold 32,768 buckets fixed and
  // fill them to the target load instead of asking for a load factor alone.
  header("load sweep (32768 buckets, full)");
  for (auto ids : {Ids::Sequential, Ids::Tagged, Ids::Random})
    for (unsigned load : {50U, 70U, 87U}) {
      using namespace ome;
      const std::size_t live = 32768U * load / 100;
      const std::string suffix = "@" + std::to_string(load) + "%";
      lab.cell<FlatHashMap<Key, Value, Production>>("linear/fibonacci" + suffix, live, load,
                                                    ids, live, true);
      lab.cell<RobinHoodMap<Key, Value, Production>>("robin/fibonacci" + suffix, live, load,
                                                     ids, live, true);
    }
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
