#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <random>
#include <stdexcept>
#include <unordered_map>

#include "ome/concurrency/spsc_queue.hpp"
#include "ome/memory/flat_hash_map.hpp"
#include "ome/memory/object_pool.hpp"

namespace ome {
namespace {
struct alignas(128) Tracked {
  explicit Tracked(int& count, bool fail = false) : live(count) {
    if (fail) throw std::runtime_error("ctor");
    ++live;
  }
  ~Tracked() { --live; }
  int& live;
};

TEST(ObjectPoolTest, ReusesAlignedSlotsAndDestroysOutstandingObjects) {
  int live = 0;
  {
    ObjectPool<Tracked> pool(2);
    EXPECT_THROW(static_cast<void>(pool.acquire(live, true)), std::runtime_error);
    EXPECT_EQ(pool.size(), 0U);
    auto* first = pool.acquire(live);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(first) % alignof(Tracked), 0U);
    ASSERT_NE(pool.acquire(live), nullptr);
    EXPECT_EQ(pool.acquire(live), nullptr);
    EXPECT_EQ(live, 2);
    pool.release(first);
    EXPECT_EQ(live, 1);
    EXPECT_EQ(pool.acquire(live), first);
  }
  EXPECT_EQ(live, 0);
}

TEST(ObjectPoolTest, ZeroCapacity) {
  ObjectPool<int> pool(0);
  EXPECT_EQ(pool.acquire(1), nullptr);
}

TEST(FlatMapTest, ShiftsAcrossWrapAroundWithoutMovingHomeKeys) {
  FlatHashMap<int, int> map(4);
  for (int key : {7, 0, 15, 8}) ASSERT_TRUE(map.insert(key, 2 * key));
  EXPECT_FALSE(map.insert(2, 1));
  EXPECT_TRUE(map.erase(7));
  EXPECT_FALSE(map.insert(8, -1));
  const auto& view = map;
  for (int key : {0, 15, 8}) {
    ASSERT_NE(view.find(key), nullptr);
    EXPECT_EQ(*view.find(key), 2 * key);
  }
  EXPECT_FALSE(map.erase(7));
  EXPECT_TRUE(map.insert(23, 46));
  int count = 0;
  map.for_each([&](int key, int value) {
    EXPECT_EQ(value, key * 2);
    ++count;
  });
  EXPECT_EQ(count, 4);
}

struct CollisionHash {
  std::size_t operator()(int i) const { return (i & 3) + 126; }
};

TEST(FlatMapTest, RandomizedAgainstUnorderedMap) {
  FlatHashMap<int, int, CollisionHash> fast(64);
  std::unordered_map<int, int> expected;
  std::mt19937 rng(589);
  for (int i = 0; i < 20000; ++i) {
    const auto key = static_cast<int>(rng() % 160);
    if (rng() & 1) {
      const bool inserted = expected.size() < 64 && expected.emplace(key, i).second;
      ASSERT_EQ(fast.insert(key, i), inserted);
    } else {
      ASSERT_EQ(fast.erase(key), expected.erase(key) != 0);
    }
    ASSERT_EQ(fast.size(), expected.size());
    if (i % 100 == 0) {
      for (const auto& [k, v] : expected) {
        ASSERT_NE(fast.find(k), nullptr);
        ASSERT_EQ(*fast.find(k), v);
      }
    }
  }
}

TEST(SpscTest, RejectsInvalidCapacity) {
  EXPECT_THROW(SpscQueue<int>(0), std::invalid_argument);
  EXPECT_THROW(SpscQueue<int>(3), std::invalid_argument);
}

TEST(SpscTest, FillsAllSlotsAndDoesNotMoveWhenFull) {
  SpscQueue<std::unique_ptr<int>> q(1);
  auto first = std::make_unique<int>(7);
  auto second = std::make_unique<int>(8);
  EXPECT_TRUE(q.push(std::move(first)));
  EXPECT_FALSE(q.push(std::move(second)));
  ASSERT_NE(second, nullptr);
  ASSERT_TRUE(q.pop(first));
  EXPECT_EQ(*first, 7);
  EXPECT_FALSE(q.pop(first));
  EXPECT_TRUE(q.push(std::move(second)));
}

TEST(SpscTest, DestroysPendingObjects) {
  int live = 0;
  {
    SpscQueue<Tracked> q(2);
    EXPECT_TRUE(q.emplace(live));
    EXPECT_EQ(live, 1);
  }
  EXPECT_EQ(live, 0);
}
}  // namespace
}  // namespace ome
