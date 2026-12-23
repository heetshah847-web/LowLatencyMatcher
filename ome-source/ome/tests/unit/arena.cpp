#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <new>
#include <vector>

#include "ome/memory/arena.hpp"
#include "ome/memory/counting_resource.hpp"

namespace ome {
namespace {

bool aligned(const void* p, std::size_t align) {
  return reinterpret_cast<std::uintptr_t>(p) % align == 0;
}

TEST(BoundedArena, BumpsAndAligns) {
  BoundedArena arena(256);
  auto* a = arena.try_allocate(1, 1);
  auto* b = arena.try_allocate(8, 8);
  auto* c = arena.try_allocate(3, 64);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_NE(c, nullptr);
  EXPECT_TRUE(aligned(b, 8));
  EXPECT_TRUE(aligned(c, 64));
  EXPECT_LT(a, b);
  EXPECT_LT(b, c);
  EXPECT_EQ(arena.allocations(), 3u);
  EXPECT_LE(arena.used(), 256u);
  EXPECT_EQ(arena.high_water(), arena.used());
}

TEST(BoundedArena, ExhaustsExactlyAtCapacity) {
  BoundedArena arena(64 * 10);
  for (int i = 0; i < 10; ++i) ASSERT_NE(arena.try_allocate(64, 16), nullptr) << i;
  EXPECT_EQ(arena.used(), 640u);
  EXPECT_EQ(arena.try_allocate(1, 1), nullptr);
  EXPECT_EQ(arena.failures(), 1u);
  // An oversized request must not wrap the offset arithmetic.
  EXPECT_EQ(arena.try_allocate(SIZE_MAX, 1), nullptr);
  EXPECT_EQ(arena.failures(), 2u);
}

TEST(BoundedArena, ReleaseDoesNotReclaimUntilReset) {
  BoundedArena arena(128);
  auto* first = arena.try_allocate(64, 8);
  ASSERT_NE(arena.try_allocate(64, 8), nullptr);
  arena.release(64);
  arena.release(64);
  EXPECT_EQ(arena.dead(), 128u);
  EXPECT_EQ(arena.try_allocate(64, 8), nullptr) << "freed bytes are not reusable";
  arena.reset();
  EXPECT_EQ(arena.used(), 0u);
  EXPECT_EQ(arena.dead(), 0u);
  EXPECT_EQ(arena.high_water(), 128u);
  EXPECT_EQ(arena.try_allocate(64, 8), first) << "reset rewinds to the start";
}

TEST(BoundedArena, PmrInterfaceThrowsWhenFull) {
  BoundedArena arena(4 * sizeof(int));
  std::pmr::vector<int> v(&arena);
  v.reserve(4);
  for (int i = 0; i < 4; ++i) v.push_back(i);
  EXPECT_THROW(v.push_back(4), std::bad_alloc);
  EXPECT_EQ(v.size(), 4u);
}

TEST(CountingResource, CountsUpstreamTraffic) {
  CountingResource counting;
  {
    std::pmr::vector<std::uint64_t> v(&counting);
    for (int i = 0; i < 100; ++i) v.push_back(static_cast<std::uint64_t>(i));
    EXPECT_GE(counting.allocations(), 2u);
    EXPECT_GE(counting.bytes_live(), 100 * sizeof(std::uint64_t));
  }
  EXPECT_EQ(counting.allocations(), counting.deallocations());
  EXPECT_EQ(counting.bytes_live(), 0u);
  EXPECT_GE(counting.bytes_high_water(), 100 * sizeof(std::uint64_t));
}

TEST(CountingResource, SeesPoolResourceReuse) {
  CountingResource counting;
  std::pmr::unsynchronized_pool_resource pool(&counting);
  std::vector<void*> blocks;
  for (int i = 0; i < 1000; ++i) blocks.push_back(pool.allocate(64, 8));
  const auto after_fill = counting.allocations();
  for (auto* p : blocks) pool.deallocate(p, 64, 8);
  blocks.clear();
  for (int i = 0; i < 1000; ++i) blocks.push_back(pool.allocate(64, 8));
  EXPECT_EQ(counting.allocations(), after_fill) << "refill reuses freed blocks";
  for (auto* p : blocks) pool.deallocate(p, 64, 8);
}

}  // namespace
}  // namespace ome
