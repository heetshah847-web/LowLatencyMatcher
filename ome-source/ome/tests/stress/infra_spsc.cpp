#include <gtest/gtest.h>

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

TEST(SpscTest, PublishesWholeMessagesInOrder) {
  struct Message {
    std::uint64_t seq;
    std::uint64_t complement;
  };
  constexpr std::uint64_t kCount = 1000000;
  SpscQueue<Message> q(128);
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
}  // namespace ome
