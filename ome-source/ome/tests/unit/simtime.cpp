#include <gtest/gtest.h>

#include <algorithm>
#include <array>

#include <set>
#include <tuple>
#include <string>
#include <vector>

#include "ome/simtime/event_queue.hpp"
#include "ome/simtime/rng.hpp"

namespace ome::simtime {
namespace {

TEST(SimRng, MatchesPublishedSplitMix64Sequence) {
  // Reference outputs of SplitMix64 from state 0. A change here would break
  // the reproducibility of every recorded simulation seed.
  Rng rng(0);
  EXPECT_EQ(rng.next(), 0xe220a8397b1dcdafULL);
  EXPECT_EQ(rng.next(), 0x6e789e6aa1b965f4ULL);
  EXPECT_EQ(rng.next(), 0x06c45d188009454fULL);
}

TEST(SimRng, SameSeedSameStream) {
  Rng a(42), b(42), c(43);
  bool differs = false;
  for (int i = 0; i < 1000; ++i) {
    const auto x = a.next();
    EXPECT_EQ(x, b.next());
    differs |= x != c.next();
  }
  EXPECT_TRUE(differs);
}

TEST(SimRng, BetweenStaysInsideInclusiveBoundsAndHitsBoth) {
  Rng rng(7);
  bool lo = false, hi = false;
  for (int i = 0; i < 10000; ++i) {
    const auto x = rng.between(-3, 3);
    ASSERT_GE(x, -3);
    ASSERT_LE(x, 3);
    lo |= x == -3;
    hi |= x == 3;
  }
  EXPECT_TRUE(lo && hi);
  EXPECT_EQ(rng.between(5, 5), 5);
  EXPECT_EQ(rng.below(0), 0U);
}

TEST(SimRng, BelowIsRoughlyUniform) {
  Rng rng(11);
  std::array<int, 10> counts{};
  constexpr int kDraws = 100000;
  for (int i = 0; i < kDraws; ++i) ++counts[rng.below(10)];
  // Each bucket expects 10,000; 5 sigma is about 475.
  for (auto c : counts) EXPECT_NEAR(c, kDraws / 10, 500);
}

TEST(SimRng, ChanceHonoursExtremesAndRate) {
  Rng rng(3);
  int hits = 0;
  for (int i = 0; i < 100000; ++i) {
    EXPECT_FALSE(rng.chance(0));
    EXPECT_TRUE(rng.chance(1'000'000));
    hits += rng.chance(250'000);
  }
  EXPECT_NEAR(hits, 25000, 700);
}

TEST(SimRng, StreamsAreIndependentAndStable) {
  std::set<std::uint64_t> firsts;
  for (std::uint64_t id = 0; id < 64; ++id) firsts.insert(Rng::stream(42, id).next());
  EXPECT_EQ(firsts.size(), 64U);
  // Deriving another stream does not disturb an existing one.
  auto a = Rng::stream(42, 5);
  auto b = Rng::stream(42, 5);
  (void)Rng::stream(42, 6).next();
  EXPECT_EQ(a.next(), b.next());
}

TEST(SimQueue, PopsByTimeThenStageThenParticipantThenPushOrder) {
  EventQueue<std::string> q;
  q.push(20, Stage::Arrive, 0, "late");
  q.push(10, Stage::Send, 0, "send");
  q.push(10, Stage::Arrive, 2, "arrive p2");
  q.push(10, Stage::Arrive, 1, "arrive p1 first");
  q.push(10, Stage::Arrive, 1, "arrive p1 second");
  q.push(10, Stage::Wake, 9, "wake");
  q.push(10, Stage::Deliver, 9, "deliver");
  q.push(10, Stage::Done, 9, "done");
  std::vector<std::string> order;
  while (!q.empty()) order.push_back(q.pop().value);
  const std::vector<std::string> expected{"done",           "deliver",          "wake",
                                          "arrive p1 first", "arrive p1 second", "arrive p2",
                                          "send",           "late"};
  EXPECT_EQ(order, expected);
}

TEST(SimQueue, OrderDoesNotDependOnHeapInsertionPattern) {
  // Push the same multiset of (time, stage, participant) in two different
  // orders. Only the push order of exact duplicates may affect the result,
  // and there are none here, so the pops must be identical.
  struct Spec {
    Nanos t;
    Stage s;
    std::uint32_t p;
  };
  std::vector<Spec> specs;
  Rng rng(5);
  for (int i = 0; i < 500; ++i)
    specs.push_back({rng.between(0, 30), static_cast<Stage>(rng.below(5)),
                     static_cast<std::uint32_t>(i)});
  auto drain = [](const std::vector<Spec>& in) {
    EventQueue<std::uint32_t> q;
    for (const auto& s : in) q.push(s.t, s.s, s.p, s.p);
    std::vector<std::uint32_t> out;
    Key last{};
    while (!q.empty()) {
      auto item = q.pop();
      EXPECT_LE(std::make_tuple(last.time, last.stage, last.participant),
                std::make_tuple(item.key.time, item.key.stage, item.key.participant));
      last = item.key;
      out.push_back(item.value);
    }
    return out;
  };
  auto reversed = specs;
  std::reverse(reversed.begin(), reversed.end());
  EXPECT_EQ(drain(specs), drain(reversed));
}

TEST(SimQueue, MovesPayloadsAndReportsTop) {
  EventQueue<std::vector<int>> q;
  q.push(5, Stage::Wake, 0, std::vector<int>(100, 1));
  const auto key = q.push(3, Stage::Wake, 0, std::vector<int>{7});
  EXPECT_EQ(q.size(), 2U);
  EXPECT_EQ(q.top(), key);
  EXPECT_EQ(q.pop().value, std::vector<int>{7});
  EXPECT_EQ(q.pop().value.size(), 100U);
  EXPECT_TRUE(q.empty());
}

}  // namespace
}  // namespace ome::simtime
