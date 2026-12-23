#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "ome/core/order_book.hpp"
#include "ome/memory/flat_hash_map.hpp"
#include "ome/memory/robin_hood_map.hpp"
#include "ome/memory/swiss_map.hpp"

namespace ome {
namespace {
using Key = std::uint64_t;
struct Identity {
  std::size_t operator()(Key k) const noexcept { return k; }
};
// Four home buckets. In a 512-bucket table the run starting at 480 wraps.
struct Collide {
  std::size_t operator()(Key k) const noexcept { return (k & 3) * 97 + 480; }
};

template <class Map>
class HashMapTest : public testing::Test {};
using Maps =
    testing::Types<FlatHashMap<Key, Key, detail::OrderIdHash>, FlatHashMap<Key, Key, Identity>,
                   FlatHashMap<Key, Key, Collide>, RobinHoodMap<Key, Key, detail::OrderIdHash>,
                   RobinHoodMap<Key, Key, Identity>, RobinHoodMap<Key, Key, Collide>,
                   SwissMap<Key, Key, detail::OrderIdHash>, SwissMap<Key, Key, Identity>,
                   SwissMap<Key, Key, Collide>>;
TYPED_TEST_SUITE(HashMapTest, Maps);

template <class Map>
void expect_same(const Map& map, const std::unordered_map<Key, Key>& expected) {
  ASSERT_EQ(map.size(), expected.size());
  for (const auto& [k, v] : expected) {
    ASSERT_NE(map.find(k), nullptr) << k;
    ASSERT_EQ(*map.find(k), v);
    ASSERT_GT(map.erase_cost(k), 0U);
  }
  std::size_t visited = 0;
  map.for_each([&](Key k, Key v) {
    ++visited;
    ASSERT_EQ(expected.at(k), v);
  });
  ASSERT_EQ(visited, expected.size());
}

TYPED_TEST(HashMapTest, RandomizedAgainstUnorderedMap) {
  constexpr std::size_t kCapacity = 200;
  TypeParam map(kCapacity);
  std::unordered_map<Key, Key> expected;
  std::mt19937_64 rng(2101);
  for (int i = 0; i < 200000; ++i) {
    const Key key = rng() % 600;
    if (rng() % 3) {
      const bool inserted = expected.size() < kCapacity && expected.emplace(key, i).second;
      ASSERT_EQ(map.insert(key, i), inserted) << "step " << i;
    } else {
      const bool present = expected.count(key) != 0;
      ASSERT_EQ(map.erase_cost(key) != 0, present);
      ASSERT_EQ(map.erase(key), expected.erase(key) != 0) << "step " << i;
    }
    if (i % 997 == 0) expect_same(map, expected);
  }
  expect_same(map, expected);
}

TYPED_TEST(HashMapTest, ChurnAtCapacityKeepsEveryKey) {
  constexpr std::size_t kCapacity = 1000;
  TypeParam map(kCapacity);
  std::unordered_map<Key, Key> expected;
  std::vector<Key> live;
  Key next = 1;
  for (; live.size() < kCapacity; ++next) {
    ASSERT_TRUE(map.insert(next, next));
    expected.emplace(next, next);
    live.push_back(next);
  }
  EXPECT_FALSE(map.insert(next, next));
  std::mt19937_64 rng(77);
  for (int i = 0; i < 50000; ++i, ++next) {
    auto& slot = live[rng() % live.size()];
    ASSERT_TRUE(map.erase(slot));
    expected.erase(slot);
    ASSERT_TRUE(map.insert(next, next));
    expected.emplace(next, next);
    slot = next;
  }
  expect_same(map, expected);
}

TEST(HashMapLoad, HigherLoadStillMatchesAndRejectsBadSettings) {
  for (unsigned load : {50U, 70U, 87U, 90U}) {
    FlatHashMap<Key, Key, Identity> flat(300, load);
    RobinHoodMap<Key, Key, Collide> robin(300, load);
    for (Key k = 0; k < 300; ++k) {
      ASSERT_TRUE(flat.insert(k * 64, k));
      ASSERT_TRUE(robin.insert(k * 64, k));
    }
    EXPECT_FALSE(flat.insert(1, 1));
    for (Key k = 0; k < 300; k += 2) {
      ASSERT_TRUE(flat.erase(k * 64));
      ASSERT_TRUE(robin.erase(k * 64));
    }
    for (Key k = 1; k < 300; k += 2) {
      ASSERT_EQ(*flat.find(k * 64), k);
      ASSERT_EQ(*robin.find(k * 64), k);
    }
  }
  EXPECT_THROW((FlatHashMap<Key, Key>(10, 0)), std::invalid_argument);
  EXPECT_THROW((RobinHoodMap<Key, Key>(10, 95)), std::invalid_argument);
}

TEST(SwissMapTest, TombstonesTriggerRebuildWithoutLosingKeys) {
  SwissMap<Key, Key, Identity> map(112);  // 128 slots, rebuild at 112 used.
  for (Key k = 0; k < 112; ++k) ASSERT_TRUE(map.insert(k, k));
  ASSERT_TRUE(map.erase(5));
  EXPECT_EQ(map.tombstones(), 1U);  // Its group is full, so it cannot go empty.
  ASSERT_TRUE(map.insert(500, 500));
  EXPECT_EQ(map.rebuilds(), 1U);
  EXPECT_EQ(map.tombstones(), 0U);
  for (Key k = 0; k < 112; ++k) EXPECT_EQ(map.find(k) != nullptr, k != 5);
  EXPECT_NE(map.find(500), nullptr);
}

TEST(SwissMapTest, EraseInGroupWithSpaceLeavesNoTombstone) {
  SwissMap<Key, Key, Identity> map(64);
  ASSERT_TRUE(map.insert(1, 1));
  ASSERT_TRUE(map.erase(1));
  EXPECT_EQ(map.tombstones(), 0U);
  EXPECT_EQ(map.find(1), nullptr);
}
}  // namespace
}  // namespace ome
