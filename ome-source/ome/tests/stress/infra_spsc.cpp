#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <thread>

#include "ome/concurrency/spsc_queue.hpp"
#include "ome/concurrency/thread_utils.hpp"

namespace ome {
// Layout only moves the cursors: the packed queue fits in one line, the
// default keeps the shared fields and each cursor on lines of their own.
static_assert(sizeof(SpscQueue<int, spsc_layout::Packed>) <= 64);
static_assert(sizeof(SpscQueue<int, spsc_layout::Line64>) == 3 * 64);
static_assert(alignof(SpscQueue<int, spsc_layout::Line64>) == 64);
static_assert(sizeof(SpscQueue<int, spsc_layout::Line128>) == 3 * 128);
static_assert(sizeof(SpscQueue<int>) == sizeof(SpscQueue<int, spsc_layout::Line64>));

// Every layout must keep the same ordering guarantees. Run under
// -DOME_SANITIZE=thread to check the release/acquire pairs as well.
template <typename Layout>
class SpscLayoutTest : public ::testing::Test {};
using Layouts = ::testing::Types<spsc_layout::Packed, spsc_layout::Line64, spsc_layout::Line128>;
TYPED_TEST_SUITE(SpscLayoutTest, Layouts);

TYPED_TEST(SpscLayoutTest, PublishesWholeMessagesInOrder) {
  struct Message {
    std::uint64_t seq;
    std::uint64_t complement;
  };
  constexpr std::uint64_t kCount = 1000000;
  SpscQueue<Message, TypeParam> q(128);
  std::jthread producer([&] {
    pin_thread(0);
    for (std::uint64_t i = 0; i < kCount; ++i) {
      while (!q.push({i, ~i})) spin_pause();
    }
  });
  std::uint64_t errors = 0;
  std::jthread consumer([&] {
    pin_thread(1);
    Message value{};
    for (std::uint64_t i = 0; i < kCount; ++i) {
      while (!q.pop(value)) spin_pause();
      if (i != value.seq || ~i != value.complement) ++errors;
    }
  });
  producer.join();
  consumer.join();
  EXPECT_EQ(errors, 0U);
}

// A tiny queue forces the producer to refresh its cached read index on almost
// every push, and the payload is wider than a line, so a torn or early read
// of the slot would show up as a mismatched word.
TYPED_TEST(SpscLayoutTest, WideMessagesSurviveConstantWrapAround) {
  using Message = std::array<std::uint64_t, 12>;
  constexpr std::uint64_t kCount = 200000;
  SpscQueue<Message, TypeParam> q(2);
  std::jthread producer([&] {
    pin_thread(0);
    for (std::uint64_t i = 0; i < kCount; ++i) {
      Message m;
      for (std::size_t w = 0; w < m.size(); ++w) m[w] = i * 31 + w;
      while (!q.push(m)) spin_pause();
    }
  });
  std::uint64_t errors = 0;
  std::jthread consumer([&] {
    pin_thread(1);
    Message m{};
    for (std::uint64_t i = 0; i < kCount; ++i) {
      while (!q.pop(m)) spin_pause();
      for (std::size_t w = 0; w < m.size(); ++w) errors += m[w] != i * 31 + w;
    }
  });
  producer.join();
  consumer.join();
  EXPECT_EQ(errors, 0U);
}
}  // namespace ome
