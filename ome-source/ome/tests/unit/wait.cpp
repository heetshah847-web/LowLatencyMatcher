#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#include "ome/concurrency/spsc_queue.hpp"
#include "ome/sched/wait.hpp"

namespace ome {
namespace {
using namespace std::chrono_literals;

TEST(WaitPolicy, ParsesAndPrints) {
  EXPECT_EQ(to_string(*parse_wait("spin")), "spin");
  EXPECT_EQ(to_string(*parse_wait("adaptive")), "adaptive:512:10");
  EXPECT_EQ(to_string(*parse_wait("adaptive:64")), "adaptive:64:10");
  EXPECT_EQ(to_string(*parse_wait("adaptive:64:50")), "adaptive:64:50");
  EXPECT_EQ(to_string(*parse_wait("block")), "block:0");
  EXPECT_EQ(to_string(*parse_wait("block:2000")), "block:2000");
  EXPECT_EQ(*parse_wait("adaptive"), WaitPolicy{});
  for (auto bad : {"", "spinning", "spin:3", "block:", "block:x", "adaptive:1:2:3", "block:-1",
                   "adaptive::5"})
    EXPECT_FALSE(parse_wait(bad)) << bad;
}

TEST(EventCount, TimesOutWithoutNotifyAndWakesWithIt) {
  EventCount events;
  auto key = events.prepare();
  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(events.wait(key, false, 20ms));
  EXPECT_GE(std::chrono::steady_clock::now() - start, 15ms);

  key = events.prepare();
  std::jthread waker([&] {
    std::this_thread::sleep_for(5ms);
    events.notify();
  });
  EXPECT_TRUE(events.wait(key, false, 10s));
  // Nobody waiting: notify is a fence and a load, and must not hang.
  events.notify();
}

class Handoff : public testing::TestWithParam<const char*> {};

// Items arrive in short runs separated by gaps long enough for the adaptive
// and blocking consumers to go to sleep. Every item must arrive in order.
TEST_P(Handoff, DeliversEverythingAcrossIdleGaps) {
  const auto policy = *parse_wait(GetParam());
  SpscQueue<std::uint64_t> queue(64);
  Waiter waiter(policy);
  constexpr std::uint64_t kItems = 20000;
  std::atomic<bool> failed = false;
  std::jthread consumer([&] {
    for (std::uint64_t expected = 1; expected <= kItems; ++expected) {
      std::uint64_t got = 0;
      waiter.wait([&] { return queue.pop(got); });
      if (got != expected) failed = true;
    }
  });
  for (std::uint64_t i = 1; i <= kItems; ++i) {
    while (!queue.push(i)) spin_pause();
    waiter.notify();
    if (i % 2000 == 0) std::this_thread::sleep_for(2ms);
  }
  consumer.join();
  EXPECT_FALSE(failed);
  if (policy.kind == WaitKind::Spin)
    EXPECT_EQ(waiter.sleeps(), 0U);
  else
    EXPECT_GT(waiter.sleeps(), 0U);
}

// A blocked consumer must notice a stop request that comes with a notify.
TEST_P(Handoff, StopWakesAnIdleConsumer) {
  const auto policy = *parse_wait(GetParam());
  Waiter waiter(policy);
  std::atomic<bool> stop = false;
  std::jthread consumer([&] { waiter.wait([&] { return stop.load(); }); });
  std::this_thread::sleep_for(5ms);
  stop = true;
  waiter.notify();
  consumer.join();
}

INSTANTIATE_TEST_SUITE_P(Policies, Handoff,
                         testing::Values("spin", "adaptive", "adaptive:0:50", "block",
                                         "block:256"),
                         [](const auto& info) {
                           std::string name = info.param;
                           for (auto& c : name)
                             if (c == ':') c = '_';
                           return name;
                         });
}  // namespace
}  // namespace ome
