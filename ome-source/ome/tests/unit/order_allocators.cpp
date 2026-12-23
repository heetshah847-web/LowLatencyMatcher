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
