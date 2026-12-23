#include <gtest/gtest.h>

#include <cstdint>
#include <thread>

#include "ome/concurrency/spsc_queue.hpp"
#include "ome/concurrency/thread_utils.hpp"

namespace ome {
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
