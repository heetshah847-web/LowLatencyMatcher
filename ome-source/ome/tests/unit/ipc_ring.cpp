#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>

#include "ome/ipc/channel.hpp"
#include "ome/ipc/region.hpp"
#include "ome/ipc/ring.hpp"

namespace ome::ipc {
namespace {
using namespace std::chrono_literals;

std::string unique_name(const char* what) {
  return "/ome-laneC-" + std::string(what) + "-" + std::to_string(::getpid());
}

struct Item {
  std::uint64_t value;
  std::uint64_t check;
};
Item item(std::uint64_t v) { return {v, ~v}; }

const WaitPolicy kBlock{WaitKind::Block, 64, {}};
auto forever = [] { return true; };

TEST(ShmRing, WrapsAroundCapacityAndTheSixtyFourBitIndex) {
  for (std::uint64_t start : {std::uint64_t{0}, std::numeric_limits<std::uint64_t>::max() - 20}) {
    auto region = Region::create(unique_name("wrap"), ring_bytes(8, sizeof(Item)));
    Ring<Item> ring(init_ring(region.base(), 8, sizeof(Item), start));
    std::uint64_t next_in = 0, next_out = 0;
    // Uneven push/pop runs so the occupied span crosses the end of the
    // buffer (and, for the second start, index 2^64) at many offsets.
    for (int round = 0; round < 200; ++round) {
      for (int i = 0; i < round % 7 + 1; ++i)
        if (ring.try_push(item(next_in))) ++next_in;
      for (int i = 0; i < round % 5 + 1; ++i) {
        Item out{};
        if (!ring.try_pop(out)) break;
        ASSERT_EQ(out.value, next_out);
        ASSERT_EQ(out.check, ~next_out);
        ++next_out;
      }
    }
    EXPECT_GT(next_in, 400U);
    if (start) {
      EXPECT_LT(ring.header()->write.load(), start);  // wrapped past 2^64
    }
  }
}

TEST(ShmRing, FullRingRefusesUntilOneIsPopped) {
  auto region = Region::create(unique_name("full"), ring_bytes(4, sizeof(Item)));
  Ring<Item> ring(init_ring(region.base(), 4, sizeof(Item)));
  for (std::uint64_t i = 0; i < 4; ++i) EXPECT_TRUE(ring.try_push(item(i)));
  EXPECT_FALSE(ring.try_push(item(99)));
  Item out{};
  ASSERT_TRUE(ring.try_pop(out));
  EXPECT_EQ(out.value, 0U);
  EXPECT_TRUE(ring.try_push(item(4)));
  EXPECT_FALSE(ring.try_push(item(99)));
  for (std::uint64_t i = 1; i <= 4; ++i) {
    ASSERT_TRUE(ring.try_pop(out));
    EXPECT_EQ(out.value, i);
  }
  EXPECT_FALSE(ring.try_pop(out));
}

TEST(ShmRing, RejectsBadGeometry) {
  auto region = Region::create(unique_name("geom"), ring_bytes(8, sizeof(Item)) + 64);
  EXPECT_THROW(init_ring(region.base(), 6, sizeof(Item)), std::invalid_argument);
  EXPECT_THROW(init_ring(region.base() + 8, 8, sizeof(Item)), std::invalid_argument);
  init_ring(region.base(), 8, sizeof(Item));
  EXPECT_THROW(Ring<std::uint64_t>(reinterpret_cast<RingHeader*>(region.base())),
               std::invalid_argument);
}

// Two mappings of one object sit at different virtual addresses; records and
// indices are found by offset, so either mapping sees the other's writes.
TEST(ShmRing, WorksThroughMappingsAtDifferentAddresses) {
  const auto name = unique_name("map");
  auto writer = Region::create(name, ring_bytes(16, sizeof(Item)));
  auto reader = Region::open(name);
  ASSERT_NE(writer.base(), reader.base());
  Ring<Item> producer(init_ring(writer.base(), 16, sizeof(Item)));
  Ring<Item> consumer(reinterpret_cast<RingHeader*>(reader.base()));
  for (std::uint64_t i = 0; i < 100; ++i) {
    ASSERT_TRUE(producer.try_push(item(i)));
    Item out{};
    ASSERT_TRUE(consumer.try_pop(out));
    EXPECT_EQ(out.value, i);
  }
}

// A producer blocked on a full ring sleeps on the futex and wakes when the
// consumer frees a slot; the consumer likewise sleeps on an empty ring.
TEST(ShmRing, BlockingPushAndPopAcrossThreads) {
  auto region = Region::create(unique_name("block"), ring_bytes(4, sizeof(Item)));
  auto* header = init_ring(region.base(), 4, sizeof(Item));
  constexpr std::uint64_t kCount = 20000;
  std::jthread consumer([header] {
    Ring<Item> ring(header);
    for (std::uint64_t i = 0; i < kCount; ++i) {
      Item out{};
      ASSERT_TRUE(ring.pop(out, kBlock, forever));
      ASSERT_EQ(out.value, i);
      if (i % 4096 == 0) std::this_thread::sleep_for(2ms);  // let the producer fill up
    }
  });
  Ring<Item> ring(header);
  for (std::uint64_t i = 0; i < kCount; ++i) ASSERT_TRUE(ring.push(item(i), kBlock, forever));
}

// The `alive` callback ends a wait nobody will satisfy.
TEST(ShmRing, WaitGivesUpWhenThePeerIsGone) {
  auto region = Region::create(unique_name("alive"), ring_bytes(2, sizeof(Item)));
  Ring<Item> ring(init_ring(region.base(), 2, sizeof(Item)));
  const auto deadline = std::chrono::steady_clock::now() + 30ms;
  auto alive = [&] { return std::chrono::steady_clock::now() < deadline; };
  Item out{};
  EXPECT_FALSE(ring.pop(out, kBlock, alive, 5ms));
  ASSERT_TRUE(ring.try_push(item(1)));
  ASSERT_TRUE(ring.try_push(item(2)));
  const auto later = std::chrono::steady_clock::now() + 30ms;
  EXPECT_FALSE(ring.push(item(3), kBlock, [&] { return std::chrono::steady_clock::now() < later; },
                         5ms));
}

// A separate process with its own address space consumes through a tiny
// ring, so the parent spends most of the run blocked on a full ring.
TEST(ShmRing, CrossProcessStreamThroughAFullRing) {
  const auto name = unique_name("proc");
  auto region = Region::create(name, ring_bytes(4, sizeof(Item)));
  auto* header = init_ring(region.base(), 4, sizeof(Item));
  constexpr std::uint64_t kCount = 50000;
  const pid_t child = ::fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    int status = 0;
    try {
      auto mine = Region::open(name);
      Ring<Item> ring(reinterpret_cast<RingHeader*>(mine.base()));
      for (std::uint64_t i = 0; i < kCount && status == 0; ++i) {
        Item out{};
        if (!ring.pop(out, kBlock, [] { return process_alive(::getppid()); }) ||
            out.value != i || out.check != ~i)
          status = 1;
      }
    } catch (...) {
      status = 2;
    }
    ::_exit(status);
  }
  Ring<Item> ring(header);
  for (std::uint64_t i = 0; i < kCount; ++i)
    ASSERT_TRUE(ring.push(item(i), kBlock, [&] { return process_alive(child); }));
  int status = -1;
  ASSERT_EQ(::waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST(ShmRegion, CreatorUnlinksTheName) {
  const auto name = unique_name("unlink");
  { auto region = Region::create(name, 4096); }
  EXPECT_THROW(Region::open(name), std::system_error);
}
}  // namespace
}  // namespace ome::ipc
