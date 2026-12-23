#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <random>
#include <set>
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
