// P20 allocator lab: how the way order objects are obtained shapes latency,
// allocation counts and memory footprint.
//
// Every store gets the same seeded stream of cancel+add pairs on engine-sized
// orders (ome::detail::Order, 64 bytes). This binary replaces the global
// operator new and delete to count calls and live heap bytes (usable size,
// including malloc rounding), so "allocs" means real trips to malloc whether
// they come from the store itself or from a PMR upstream.
#include <malloc.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory_resource>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "bench/histogram.hpp"
#include "bench/timer.hpp"
#include "ome/concurrency/thread_utils.hpp"
#include "ome/core/order_book.hpp"
#include "ome/memory/order_allocators.hpp"

namespace heap {
// Single-threaded lab: plain counters are enough.
std::uint64_t calls = 0;
std::uint64_t live = 0;
std::uint64_t peak = 0;
void* allocate(std::size_t bytes, std::size_t align) {
  if (!bytes) bytes = 1;
  void* p = nullptr;
  if (align <= alignof(std::max_align_t))
    p = std::malloc(bytes);
  else if (posix_memalign(&p, align, bytes) != 0)
    p = nullptr;
  if (!p) return nullptr;
  ++calls;
  live += malloc_usable_size(p);
  peak = std::max(peak, live);
  return p;
}
void release(void* p) noexcept {
  if (!p) return;
  live -= malloc_usable_size(p);
  std::free(p);
}
void* checked(std::size_t bytes, std::size_t align) {
  if (void* p = allocate(bytes, align)) return p;
  throw std::bad_alloc();
}
}  // namespace heap

void* operator new(std::size_t n) { return heap::checked(n, 0); }
void* operator new[](std::size_t n) { return heap::checked(n, 0); }
void* operator new(std::size_t n, std::align_val_t a) {
  return heap::checked(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a) {
  return heap::checked(n, static_cast<std::size_t>(a));
}
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return heap::allocate(n, 0); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
  return heap::allocate(n, 0);
}
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
  return heap::allocate(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
  return heap::allocate(n, static_cast<std::size_t>(a));
}
void operator delete(void* p) noexcept { heap::release(p); }
void operator delete[](void* p) noexcept { heap::release(p); }
void operator delete(void* p, std::size_t) noexcept { heap::release(p); }
void operator delete[](void* p, std::size_t) noexcept { heap::release(p); }
void operator delete(void* p, std::align_val_t) noexcept { heap::release(p); }
void operator delete[](void* p, std::align_val_t) noexcept { heap::release(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { heap::release(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { heap::release(p); }

namespace {
using ome::bench::Timer;
using Order = ome::detail::Order;
using namespace ome::alloc;
using ome::BoundedArena;
using ome::CountingResource;

volatile std::uint64_t g_sink = 0;
constexpr int kRounds = 11;

Order make_order(std::uint64_t id) {
  return Order{ome::NewOrder{id, 1, ome::Side::Buy, ome::OrderType::Limit,
                             ome::TimeInForce::GTC, ome::Price(1000 + id % 64),
                             static_cast<ome::Quantity>(1 + id % 100)},
               id};
}

std::string kib(std::uint64_t bytes) { return std::to_string((bytes + 512) / 1024); }

std::uint64_t parse(std::string_view arg) {
  std::uint64_t n{};
  const auto* end = arg.data() + arg.size();
  const auto result = std::from_chars(arg.data(), end, n);
  if (result.ec != std::errc{} || result.ptr != end || !n)
    throw std::invalid_argument("usage: ome_alloc_lab [pairs per round] [seed]");
  return n;
}

struct Lab {
  std::size_t pairs;
  std::uint64_t seed;
  Timer timer;
};

// ---------------------------------------------------------------- churn --
// Fill `live` orders, then replace a seeded random victim `pairs` times. Each
// timed pair reads the victim first, as a cancel does, then destroys it and
// creates a new order in its place.
struct ChurnCell {
  double batch_ns = 0;          // untimed median ns per cancel+add pair
  double batch_min = 0;         // fastest round: least disturbed by other load
  ome::Histogram pair;          // RDTSCP around each pair
  double allocs_per_pair = 0;   // global operator new calls in steady state
  std::uint64_t fill_allocs = 0;
  std::uint64_t heap_peak = 0;  // peak heap bytes above the starting point
  std::uint64_t reserved = 0;   // store.reserved_bytes() after the churn
  double footprint = 0;         // distinct addresses handed out / live
  std::size_t failures = 0;
};

template <class Store>
ChurnCell churn(const Lab& lab, std::size_t capacity, std::size_t live) {
  ChurnCell cell;
  std::vector<std::uint32_t> victims(lab.pairs);
  std::mt19937_64 rng(lab.seed + live);
  for (auto& v : victims) v = static_cast<std::uint32_t>(rng() % live);
  std::vector<Order*> slots(live);
  std::vector<const void*> seen;
  seen.reserve(live + lab.pairs);

  auto fill = [&](Store& store) {
    for (std::size_t i = 0; i < live; ++i) slots[i] = store.create(make_order(i + 1));
  };
  auto drain = [&](Store& store) {
    for (auto*& p : slots)
      if (p) store.destroy(std::exchange(p, nullptr));
  };

  {  // Counting round: allocation calls, heap peak and distinct addresses.
    const auto base = heap::live;
    heap::peak = heap::live;
    const auto before_fill = heap::calls;
    Store store(capacity);
    fill(store);
    cell.fill_allocs = heap::calls - before_fill;
    for (auto* p : slots) seen.push_back(p);
    const auto before = heap::calls;
    std::uint64_t id = live + 1;
    for (auto v : victims) {
      store.destroy(slots[v]);
      slots[v] = store.create(make_order(id++));
      if (!slots[v]) {
        ++cell.failures;
        break;
      }
      seen.push_back(slots[v]);
    }
    cell.allocs_per_pair =
        static_cast<double>(heap::calls - before) / static_cast<double>(lab.pairs);
    cell.heap_peak = heap::peak - base;
    cell.reserved = store.reserved_bytes();
    drain(store);
    std::sort(seen.begin(), seen.end());
    cell.footprint = static_cast<double>(std::unique(seen.begin(), seen.end()) - seen.begin()) /
                     static_cast<double>(live);
  }
  if (cell.failures) return cell;

  std::vector<double> rounds;
  for (int r = 0; r < kRounds; ++r) {
    Store store(capacity);
    fill(store);
    std::uint64_t id = live + 1, sum = 0;
    const auto start = lab.timer.read();
    for (auto v : victims) {
      sum += slots[v]->data.qty;  // a cancel reads the order before unlinking it
      store.destroy(slots[v]);
      slots[v] = store.create(make_order(id++));
    }
    const auto elapsed = lab.timer.nanoseconds(lab.timer.read() - start);
    g_sink = g_sink + sum;
    rounds.push_back(static_cast<double>(elapsed) / static_cast<double>(lab.pairs));
    drain(store);
  }
  std::sort(rounds.begin(), rounds.end());
  cell.batch_ns = rounds[kRounds / 2];
  cell.batch_min = rounds.front();

  Store store(capacity);
  fill(store);
  std::uint64_t id = live + 1;
  for (auto v : victims) {
    const auto a = lab.timer.read();
    g_sink = g_sink + slots[v]->data.qty;
    store.destroy(slots[v]);
    slots[v] = store.create(make_order(id++));
    const auto b = lab.timer.read();
    cell.pair.add(lab.timer.nanoseconds(b - a));
  }
  drain(store);
  return cell;
}

void churn_header() {
  std::cout << std::left << std::setw(16) << "store" << std::right << std::setw(7) << "live"
            << std::setw(8) << "batch" << std::setw(7) << "bmin" << std::setw(7) << "p50" << std::setw(7) << "p99"
            << std::setw(9) << "max" << std::setw(9) << "allocs/p" << std::setw(8)
            << "fill.al" << std::setw(10) << "heapKiB" << std::setw(10) << "resvKiB"
            << std::setw(8) << "addr/L" << '\n';
}

template <class Store>
void churn_row(const Lab& lab, std::size_t capacity, std::size_t live) {
  const auto c = churn<Store>(lab, capacity, live);
  std::cout << std::left << std::setw(16) << Store::kName << std::right << std::setw(7) << live;
  if (c.failures) {
    std::cout << "  exhausted during churn\n";
    return;
  }
  std::cout << std::fixed << std::setprecision(1) << std::setw(8) << c.batch_ns << std::setw(7) << c.batch_min << std::setw(7)
            << c.pair.percentile(50) << std::setw(7) << c.pair.percentile(99) << std::setw(9)
            << c.pair.max() << std::setprecision(3) << std::setw(9) << c.allocs_per_pair
            << std::setw(8) << c.fill_allocs << std::setw(10) << kib(c.heap_peak)
            << std::setw(10) << kib(c.reserved) << std::setprecision(2) << std::setw(8)
            << c.footprint << '\n';
}

void churn_section(const Lab& lab) {
  constexpr std::size_t kCapacity = 131072;
  std::cout << "== steady churn: fill `live`, then " << lab.pairs
            << " seeded cancel+add pairs (bounded stores: capacity " << kCapacity
            << " orders = " << kib(kCapacity * sizeof(Order)) << " KiB)\n";
  churn_header();
  for (std::size_t live : {64U, 1024U, 16384U, 65536U}) {
    churn_row<NewDeleteStore<Order>>(lab, kCapacity, live);
    churn_row<PoolStore<Order>>(lab, kCapacity, live);
    churn_row<ArenaStore<Order>>(lab, kCapacity, live);
    churn_row<PmrPoolStore<Order>>(lab, kCapacity, live);
    churn_row<PmrMonotonicStore<Order>>(lab, kCapacity, live);
    churn_row<PmrFixedPoolStore<Order>>(lab, kCapacity, live);
  }
  std::cout << '\n';
}

// ----------------------------------------------------------- exhaustion --
template <class Store>
void exhaustion_row(std::size_t capacity) {
  const auto calls = heap::calls;
  Store store(capacity);
  std::vector<Order*> live;
  live.reserve(2 * capacity);
  const auto reserve_calls = heap::calls;
  while (live.size() < 2 * capacity) {
    auto* p = store.create(make_order(live.size() + 1));
    if (!p) break;
    live.push_back(p);
  }
  const auto held = live.size();
  // Cancel one order in the middle, then add one.
  auto*& middle = live[held / 2];
  auto* freed = middle;
  store.destroy(middle);
  middle = store.create(make_order(0));
  const char* one = !middle ? "fails" : middle == freed ? "same slot" : "new slot";
  if (!middle) {
    middle = live.back();
    live.pop_back();
  }
  // Cancel everything, then add up to capacity again.
  for (auto* p : live) store.destroy(p);
  live.clear();
  while (live.size() < capacity) {
    auto* p = store.create(make_order(live.size() + 1));
    if (!p) break;
    live.push_back(p);
  }
  const auto refill = live.size();
  for (auto* p : live) store.destroy(p);
  std::cout << std::left << std::setw(16) << Store::kName << std::right << std::setw(10)
            << (held == 2 * capacity ? std::string(">=2C") : std::to_string(held))
            << std::setw(8) << std::fixed << std::setprecision(1)
            << 100.0 * static_cast<double>(held) / static_cast<double>(capacity) << "%"
            << std::setw(12) << one << std::setw(10) << refill << std::setw(10)
            << store.stats().failures << std::setw(10) << heap::calls - reserve_calls
            << std::setw(8) << reserve_calls - calls << '\n';
}

void exhaustion_section() {
  constexpr std::size_t kCapacity = 65536;  // the engine's default order limit
  std::cout << "== exhaustion at capacity C=" << kCapacity
            << ": create until failure (stop at 2C), cancel one and add one, cancel all and "
               "refill to C\n"
            << std::left << std::setw(16) << "store" << std::right << std::setw(10) << "held"
            << std::setw(9) << "of C" << std::setw(12) << "cancel+add" << std::setw(10)
            << "refill" << std::setw(10) << "failures" << std::setw(10) << "allocs"
            << std::setw(8) << "ctor.al" << '\n';
  exhaustion_row<NewDeleteStore<Order>>(kCapacity);
  exhaustion_row<PoolStore<Order>>(kCapacity);
  exhaustion_row<ArenaStore<Order>>(kCapacity);
  exhaustion_row<PmrPoolStore<Order>>(kCapacity);
  exhaustion_row<PmrMonotonicStore<Order>>(kCapacity);
  exhaustion_row<PmrFixedPoolStore<Order>>(kCapacity);
  std::cout << '\n';
}

// ----------------------------------------------------------- long churn --
// monotonic_buffer_resource over global new with no bound: what an arena does
// under churn when nothing stops it.
template <class T>
class MonotonicGrowStore {
 public:
  static constexpr const char* kName = "pmr mono/grow";
  explicit MonotonicGrowStore(std::size_t) {}
  template <class... Args>
  T* create(Args&&... args) {
    return std::pmr::polymorphic_allocator<T>(&arena_).template new_object<T>(
        std::forward<Args>(args)...);
  }
  void destroy(T* p) noexcept { std::pmr::polymorphic_allocator<T>(&arena_).delete_object(p); }
  [[nodiscard]] const CountingResource& upstream() const noexcept { return upstream_; }

 private:
  CountingResource upstream_;
  std::pmr::monotonic_buffer_resource arena_{&upstream_};
};

std::uint64_t rss_bytes() {
  std::FILE* f = std::fopen("/proc/self/statm", "r");
  if (!f) return 0;
  unsigned long size = 0, resident = 0;
  const int n = std::fscanf(f, "%lu %lu", &size, &resident);
  std::fclose(f);
  return n == 2 ? resident * 4096ULL : 0;
}

template <class Store>
void long_churn(std::size_t capacity, std::size_t live, std::size_t pairs, std::uint64_t seed) {
  const auto heap0 = heap::live;
  const auto rss0 = rss_bytes();
  std::vector<Order*> slots(live);
  std::mt19937_64 rng(seed);
  {
    Store store(capacity);
    for (std::size_t i = 0; i < live; ++i) slots[i] = store.create(make_order(i + 1));
    std::size_t next_checkpoint = 1000, failed_at = 0;
    auto report = [&](std::size_t done) {
      std::cout << std::left << std::setw(16) << Store::kName << std::right << std::setw(10)
                << done << std::setw(11) << kib(heap::live > heap0 ? heap::live - heap0 : 0);
      if constexpr (requires { store.arena(); })
        std::cout << std::setw(11) << kib(store.arena().used());
      else if constexpr (requires { store.upstream(); })
        std::cout << std::setw(11) << kib(store.upstream().bytes_live());
      else
        std::cout << std::setw(11) << "-";
      const auto rss = rss_bytes();
      std::cout << std::setw(11) << (rss > rss0 ? kib(rss - rss0) : "0") << "  "
                << (failed_at ? "FAILED at pair " + std::to_string(failed_at) : "ok") << '\n';
    };
    for (std::size_t done = 0; done < pairs; ++done) {
      auto& slot = slots[rng() % live];
      store.destroy(slot);
      slot = store.create(make_order(live + done + 1));
      if (!slot) {
        failed_at = done + 1;
        report(done + 1);
        break;
      }
      if (done + 1 == next_checkpoint) {
        report(done + 1);
        next_checkpoint *= 10;
      }
    }
    if (!failed_at && next_checkpoint / 10 != pairs) report(pairs);
    for (auto* p : slots)
      if (p) store.destroy(p);
  }
}

void long_churn_section(std::uint64_t seed) {
  constexpr std::size_t kCapacity = 65536, kLive = 1024, kPairs = 2'000'000;
  std::cout << "== long churn: " << kLive << " live orders, " << kPairs
            << " cancel+add pairs, bounded stores sized for C=" << kCapacity << '\n'
            << "heapKiB: live heap above the start. cursorKiB: arena bytes used, or bytes "
               "drawn from upstream. rssKiB: resident set growth.\n"
            << std::left << std::setw(16) << "store" << std::right << std::setw(10) << "pairs"
            << std::setw(11) << "heapKiB" << std::setw(11) << "cursorKiB" << std::setw(11)
            << "rssKiB" << "  status\n";
  long_churn<NewDeleteStore<Order>>(kCapacity, kLive, kPairs, seed);
  long_churn<PoolStore<Order>>(kCapacity, kLive, kPairs, seed);
  long_churn<PmrPoolStore<Order>>(kCapacity, kLive, kPairs, seed);
  long_churn<ArenaStore<Order>>(kCapacity, kLive, kPairs, seed);
  long_churn<PmrMonotonicStore<Order>>(kCapacity, kLive, kPairs, seed);
  long_churn<MonotonicGrowStore<Order>>(kCapacity, kLive, kPairs, seed);
  std::cout << '\n';
}

// ------------------------------------------------------ request scratch --
// Objects that all die at the end of one request: the events of one sweep.
// Here an arena's lifetime matches the data, so reset() frees everything.
enum class Scratch { FreshVector, ReusedVector, PmrMonotonic, BoundedArena };
const char* name(Scratch s) {
  switch (s) {
    case Scratch::FreshVector:
      return "vector per request";
    case Scratch::ReusedVector:
      return "vector clear()";
    case Scratch::PmrMonotonic:
      return "pmr monotonic";
    case Scratch::BoundedArena:
      return "arena reset()";
  }
  return "?";
}

ome::Event make_event(std::uint64_t i) {
  return ome::Fill{i, i + 1, 1, ome::Price(1000 + i % 8), static_cast<ome::Quantity>(1 + i % 5)};
}
std::uint64_t consume(const auto& events) {
  std::uint64_t sum = 0;
  for (const auto& e : events)
    if (const auto* f = std::get_if<ome::Fill>(&e)) sum += f->qty;
  return sum;
}

void scratch_row(const Lab& lab, Scratch kind, std::size_t events) {
  const std::size_t requests = std::max<std::size_t>(lab.pairs / events, 64);
  constexpr std::size_t kArenaBytes = 1 << 20;
  alignas(64) static std::byte stack_buffer[kArenaBytes];
  BoundedArena arena(kArenaBytes);
  std::vector<ome::Event> reused;
  std::size_t peak_bytes = 0;
  auto one = [&](std::uint64_t r) -> std::uint64_t {
    switch (kind) {
      case Scratch::FreshVector: {
        std::vector<ome::Event> v;
        for (std::size_t i = 0; i < events; ++i) v.push_back(make_event(r + i));
        return consume(v);
      }
      case Scratch::ReusedVector: {
        reused.clear();
        for (std::size_t i = 0; i < events; ++i) reused.push_back(make_event(r + i));
        return consume(reused);
      }
      case Scratch::PmrMonotonic: {
        std::pmr::monotonic_buffer_resource mono(stack_buffer, kArenaBytes,
                                                 std::pmr::null_memory_resource());
        std::pmr::vector<ome::Event> v(&mono);
        for (std::size_t i = 0; i < events; ++i) v.push_back(make_event(r + i));
        return consume(v);
      }
      case Scratch::BoundedArena: {
        std::uint64_t sum;
        {
          std::pmr::vector<ome::Event> v(&arena);
          for (std::size_t i = 0; i < events; ++i) v.push_back(make_event(r + i));
          sum = consume(v);
        }
        peak_bytes = std::max(peak_bytes, arena.used());
        arena.reset();
        return sum;
      }
    }
    return 0;
  };
  for (std::uint64_t r = 0; r < 64; ++r) g_sink = g_sink + one(r);  // warm up, reused grows
  const auto calls = heap::calls;
  for (std::uint64_t r = 0; r < requests; ++r) g_sink = g_sink + one(r);
  const double allocs = static_cast<double>(heap::calls - calls) / static_cast<double>(requests);
  std::vector<double> rounds;
  for (int round = 0; round < kRounds; ++round) {
    std::uint64_t sum = 0;
    const auto start = lab.timer.read();
    for (std::uint64_t r = 0; r < requests; ++r) sum += one(r);
    const auto elapsed = lab.timer.nanoseconds(lab.timer.read() - start);
    g_sink = g_sink + sum;
    rounds.push_back(static_cast<double>(elapsed) / static_cast<double>(requests));
  }
  std::sort(rounds.begin(), rounds.end());
  std::cout << std::left << std::setw(20) << name(kind) << std::right << std::setw(7) << events
            << std::fixed << std::setprecision(1) << std::setw(10) << rounds[kRounds / 2]
            << std::setw(9) << rounds.front() << std::setw(10) << std::setprecision(2)
            << allocs << std::setw(12)
            << (kind == Scratch::BoundedArena ? std::to_string(peak_bytes) : std::string("-"))
            << std::setw(10) << events * sizeof(ome::Event) << '\n';
}

void scratch_section(const Lab& lab) {
  std::cout << "== request-scoped scratch: build k events (sizeof(Event)=" << sizeof(ome::Event)
            << ") per request, read them, drop them\n"
            << std::left << std::setw(20) << "container" << std::right << std::setw(7) << "k"
            << std::setw(10) << "ns/req" << std::setw(9) << "min" << std::setw(10) << "allocs/r"
            << std::setw(12) << "arenaPeakB" << std::setw(10) << "needB" << '\n';
  for (std::size_t k : {1U, 9U, 64U, 512U})
    for (auto kind : {Scratch::FreshVector, Scratch::ReusedVector, Scratch::PmrMonotonic,
                      Scratch::BoundedArena})
      scratch_row(lab, kind, k);
  std::cout << '\n';
}
}  // namespace

int main(int argc, char** argv) try {
  if (argc > 3) throw std::invalid_argument("usage: ome_alloc_lab [pairs per round] [seed]");
  // Other jobs on a shared host may pin CPU 0 too; OME_LAB_CPU picks another.
  const char* cpu_env = std::getenv("OME_LAB_CPU");
  const unsigned cpu = cpu_env ? static_cast<unsigned>(std::atoi(cpu_env)) : 0;
  const bool pinned = ome::pin_thread(cpu);
  Lab lab{argc > 1 ? parse(argv[1]) : 65536, argc > 2 ? parse(argv[2]) : 42, {}};
  ome::Histogram floor;
  for (int i = 0; i < 200000; ++i) {
    const auto a = lab.timer.read();
    floor.add(lab.timer.nanoseconds(lab.timer.read() - a));
  }
  std::cout << "P20 allocator lab clock=" << lab.timer.name() << " pinned=" << std::boolalpha
            << pinned << " cpu=" << cpu << " timer_floor_p50=" << floor.percentile(50)
            << "ns sizeof(Order)=" << sizeof(Order) << " pairs/round=" << lab.pairs
            << " seed=" << lab.seed << "\n"
            << "batch: untimed median ns per cancel+add pair over 11 rounds, bmin the fastest round. p50/p99/max: "
               "RDTSCP per pair, includes the timer floor.\n"
            << "allocs/p: global operator new calls per pair in steady state. fill.al: calls "
               "while building the store and filling it.\n"
            << "heapKiB: peak heap above the start (malloc usable size). resvKiB: bytes the "
               "store holds for objects. addr/L: distinct addresses / live.\n\n";
  churn_section(lab);
  exhaustion_section();
  long_churn_section(lab.seed);
  scratch_section(lab);
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
