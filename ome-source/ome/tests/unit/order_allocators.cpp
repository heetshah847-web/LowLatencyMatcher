#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <random>
#include <set>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "ome/core/order_book.hpp"
#include "ome/memory/order_allocators.hpp"

namespace ome::alloc {
namespace {

// Order-sized payload with a non-trivial destructor, so the tests can see
// that every store runs each destructor exactly once.
struct Tracked {
  static inline int alive = 0;
  std::uint64_t id;
  std::array<std::uint64_t, 7> fill;
  explicit Tracked(std::uint64_t i) : id(i) {
    fill.fill(~i);
    ++alive;
  }
  Tracked(const Tracked&) = delete;
  ~Tracked() { --alive; }
  [[nodiscard]] bool intact(std::uint64_t i) const {
    for (auto f : fill)
      if (f != ~i) return false;
    return id == i;
  }
};
static_assert(sizeof(Tracked) == 64);

template <class Store>
class StoreTest : public testing::Test {
 protected:
  void SetUp() override { Tracked::alive = 0; }
  void TearDown() override { EXPECT_EQ(Tracked::alive, 0); }
};
using Stores = testing::Types<NewDeleteStore<Tracked>, PoolStore<Tracked>, ArenaStore<Tracked>,
                              PmrPoolStore<Tracked>, PmrMonotonicStore<Tracked>,
                              PmrFixedPoolStore<Tracked>>;
TYPED_TEST_SUITE(StoreTest, Stores);

TYPED_TEST(StoreTest, CreateDestroyRunsEachDestructorOnce) {
  TypeParam store(64);
  std::vector<Tracked*> live;
  for (std::uint64_t i = 1; i <= 8; ++i) {
    auto* p = store.create(i);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % alignof(Tracked), 0u);
    live.push_back(p);
  }
  EXPECT_EQ(Tracked::alive, 8);
  EXPECT_EQ(std::set<Tracked*>(live.begin(), live.end()).size(), 8u);
  for (std::uint64_t i = 0; i < live.size(); ++i) EXPECT_TRUE(live[i]->intact(i + 1));
  for (auto* p : live) store.destroy(p);
  EXPECT_EQ(Tracked::alive, 0);
  const auto& s = store.stats();
  EXPECT_EQ(s.creates, 8u);
  EXPECT_EQ(s.destroys, 8u);
  EXPECT_EQ(s.live, 0u);
  EXPECT_EQ(s.peak_live, 8u);
  EXPECT_EQ(s.failures, 0u);
}

// Drive the store and a map model with the same seeded create/destroy stream.
// Every live object must keep its own contents: no two live objects may
// share storage, whatever the store reuses.
TYPED_TEST(StoreTest, RandomChurnMatchesModel) {
  constexpr std::size_t kOps = 20000;
  constexpr std::size_t kMaxLive = 512;
  for (std::uint64_t seed : {1u, 2u, 3u}) {
    TypeParam store(kOps);  // Arenas never reclaim, so give them every create.
    std::unordered_map<std::uint64_t, Tracked*> model;
    std::vector<std::uint64_t> ids;
    std::mt19937_64 rng(seed);
    std::uint64_t next = 1;
    for (std::size_t op = 0; op < kOps; ++op) {
      const bool add = ids.empty() || (ids.size() < kMaxLive && rng() % 100 < 55);
      if (add) {
        auto* p = store.create(next);
        ASSERT_NE(p, nullptr) << "seed " << seed << " op " << op;
        model.emplace(next, p);
        ids.push_back(next++);
      } else {
        const auto at = rng() % ids.size();
        const auto id = ids[at];
        ids[at] = ids.back();
        ids.pop_back();
        auto* p = model.at(id);
        ASSERT_TRUE(p->intact(id));
        store.destroy(p);
        model.erase(id);
      }
      if (op % 997 == 0)
        for (const auto& [id, p] : model) ASSERT_TRUE(p->intact(id)) << id;
      ASSERT_EQ(store.stats().live, model.size());
    }
    std::set<Tracked*> distinct;
    for (const auto& [id, p] : model) {
      ASSERT_TRUE(p->intact(id));
      distinct.insert(p);
    }
    EXPECT_EQ(distinct.size(), model.size());
    EXPECT_EQ(Tracked::alive, static_cast<int>(model.size()));
    for (const auto& [id, p] : model) store.destroy(p);
    EXPECT_EQ(store.stats().creates, store.stats().destroys);
    EXPECT_EQ(store.stats().failures, 0u);
    EXPECT_LE(store.stats().peak_live, kMaxLive);
  }
}

// Hold the live count at 16 and replace one object per step for ten times the
// capacity. Stores that reuse memory never fail. Arenas fail at the create
// that would exceed their byte budget, although only 16 objects are live.
TYPED_TEST(StoreTest, ChurnAtConstantLive) {
  constexpr std::size_t kCapacity = 1024;
  constexpr std::size_t kLive = 16;
  TypeParam store(kCapacity);
  std::vector<Tracked*> live;
  for (std::uint64_t i = 0; i < kLive; ++i) live.push_back(store.create(i));
  std::size_t first_failure = 0;
  for (std::size_t step = 0; step < 10 * kCapacity; ++step) {
    auto& slot = live[step % kLive];
    store.destroy(slot);
    slot = store.create(step);
    if (!slot) {
      first_failure = store.stats().creates + 1;
      break;
    }
  }
  constexpr bool kArena = std::is_same_v<TypeParam, ArenaStore<Tracked>> ||
                          std::is_same_v<TypeParam, PmrMonotonicStore<Tracked>>;
  if (kArena) {
    EXPECT_EQ(first_failure, kCapacity + 1) << "an arena cannot reuse freed bytes";
    EXPECT_EQ(store.stats().live, kLive - 1);
  } else {
    EXPECT_EQ(first_failure, 0u);
    EXPECT_EQ(store.stats().creates, kLive + 10 * kCapacity);
  }
  for (auto* p : live)
    if (p) store.destroy(p);
}

TEST(OrderStores, PoolExhaustsAtCapacityAndReusesLifo) {
  PoolStore<Tracked> store(8);
  std::vector<Tracked*> live;
  for (std::uint64_t i = 0; i < 8; ++i) live.push_back(store.create(i));
  EXPECT_EQ(store.create(99u), nullptr);
  EXPECT_EQ(store.stats().failures, 1u);
  auto* freed = live[3];
  store.destroy(freed);
  live[3] = store.create(42u);
  EXPECT_EQ(live[3], freed) << "the most recently freed slot comes back first";
  EXPECT_TRUE(live[3]->intact(42));
  EXPECT_EQ(store.create(99u), nullptr);
  for (auto* p : live) store.destroy(p);
}

// Cancel every third order, then add as many. Returns the freed and the
// newly handed-out addresses.
template <class Store>
std::pair<std::set<Tracked*>, std::set<Tracked*>> cancel_and_refill(Store& store) {
  std::vector<Tracked*> live;
  for (std::uint64_t i = 0; i < 256; ++i) live.push_back(store.create(i));
  std::set<Tracked*> freed, reused;
  for (std::size_t i = 0; i < live.size(); i += 3) {
    freed.insert(live[i]);
    store.destroy(live[i]);
  }
  for (std::size_t i = 0; i < live.size(); i += 3) reused.insert(live[i] = store.create(i));
  for (auto* p : live) store.destroy(p);
  return {freed, reused};
}

TEST(OrderStores, PoolReusesCancelledSlotsFirst) {
  PoolStore<Tracked> pool(256);
  const auto [freed, reused] = cancel_and_refill(pool);
  EXPECT_EQ(reused, freed);
}

// libstdc++'s pool resource first hands out never-used blocks in its newest
// chunk, so a refill need not land on the cancelled addresses. It still
// stays inside memory it already holds once warmed up.
TEST(OrderStores, PmrPoolRefillStaysInsideItsChunks) {
  PmrPoolStore<Tracked> pmr(256);
  (void)cancel_and_refill(pmr);
  const auto upstream = pmr.upstream().allocations();
  const auto bytes = pmr.reserved_bytes();
  for (int round = 0; round < 10; ++round) (void)cancel_and_refill(pmr);
  EXPECT_EQ(pmr.upstream().allocations(), upstream) << "steady churn never reaches upstream";
  EXPECT_EQ(pmr.reserved_bytes(), bytes);
}

TEST(OrderStores, ArenasRecoverOnlyThroughReset) {
  ArenaStore<Tracked> arena(4);
  PmrMonotonicStore<Tracked> monotonic(4);
  auto check = [](auto& store) {
    std::vector<Tracked*> live;
    for (std::uint64_t i = 0; i < 4; ++i) live.push_back(store.create(i));
    for (auto* p : live) store.destroy(p);
    EXPECT_EQ(store.create(9u), nullptr) << "nothing live, still exhausted";
    store.reset();
    auto* p = store.create(9u);
    ASSERT_NE(p, nullptr);
    store.destroy(p);
  };
  check(arena);
  check(monotonic);
  EXPECT_EQ(arena.arena().high_water(), 4 * sizeof(Tracked));
}

TEST(OrderStores, UnboundedStoresIgnoreCapacity) {
  NewDeleteStore<Tracked> heap(4);
  PmrPoolStore<Tracked> pmr(4);
  std::vector<Tracked*> a, b;
  for (std::uint64_t i = 0; i < 1000; ++i) {
    a.push_back(heap.create(i));
    b.push_back(pmr.create(i));
    ASSERT_NE(a.back(), nullptr);
    ASSERT_NE(b.back(), nullptr);
  }
  EXPECT_GE(pmr.reserved_bytes(), 1000 * sizeof(Tracked));
  for (auto* p : a) heap.destroy(p);
  for (auto* p : b) pmr.destroy(p);
}

// The pool resource's geometric chunks and bookkeeping share the fixed
// buffer, so the same byte budget holds fewer objects than ObjectPool.
TEST(OrderStores, PmrFixedPoolHoldsMostOfItsBudget) {
  constexpr std::size_t kCapacity = 4096;
  PmrFixedPoolStore<Tracked> store(kCapacity);
  std::vector<Tracked*> live;
  while (auto* p = store.create(live.size())) live.push_back(p);
  EXPECT_LT(live.size(), kCapacity);
  EXPECT_GT(live.size(), kCapacity * 9 / 10);
  auto* freed = live.back();
  store.destroy(freed);
  live.back() = store.create(7u);
  EXPECT_EQ(live.back(), freed);
  for (auto* p : live) store.destroy(p);
}

TEST(OrderStores, HoldEngineOrders) {
  PoolStore<ome::detail::Order> pool(4);
  ArenaStore<ome::detail::Order> arena(4);
  PmrPoolStore<ome::detail::Order> pmr(4);
  const ome::detail::Order order{NewOrder{7, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC,
                                          Price(1000), 5},
                                 3};
  for (auto* p : {pool.create(order), arena.create(order), pmr.create(order)}) {
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->data.id, 7u);
    EXPECT_EQ(p->seq, 3u);
  }
  EXPECT_EQ(pool.reserved_bytes(), 4 * sizeof(ome::detail::Order));
  EXPECT_EQ(arena.reserved_bytes(), 4 * sizeof(ome::detail::Order));
  EXPECT_GE(pmr.reserved_bytes(), sizeof(ome::detail::Order));
}

}  // namespace
}  // namespace ome::alloc
