#include <gtest/gtest.h>

#include <map>
#include <random>
#include <vector>

#include "ome/core/matching_engine.hpp"

namespace ome {
namespace {
NewOrder sell(OrderId id, Quantity qty, Account owner = 0, Quantity peak = 0) {
  return {id,  1,   Side::Sell, OrderType::Limit, TimeInForce::GTC,
          100, qty, owner,      Stp::None,        peak};
}
NewOrder buy(OrderId id, Quantity qty, Account owner = 9) {
  return {id, 1, Side::Buy, OrderType::Limit, TimeInForce::IOC, 100, qty, owner};
}
constexpr Allocation kFifo{};
constexpr Allocation kProRata{Allocation::Kind::ProRata, 0};
constexpr Allocation kSplit40{Allocation::Kind::Split, 40};

template <class Engine>
class AllocationTest : public testing::Test {
 protected:
  RecordingSink sink;
  Engine engine{sink, 512};
  void use(Allocation policy) { ASSERT_TRUE(engine.set_allocation(1, policy)); }
  void send(const Request& request) {
    sink.events.clear();
    engine.process(request);
    ASSERT_TRUE(engine.valid());
  }
  // Quantity each maker received in the last request, in event order.
  std::vector<std::pair<OrderId, Quantity>> fills() const {
    std::vector<std::pair<OrderId, Quantity>> out;
    for (const auto& e : sink.events)
      if (const auto* f = std::get_if<Fill>(&e)) out.emplace_back(f->maker, f->qty);
    return out;
  }
  void level_10_30_60() {
    send(sell(1, 10));
    send(sell(2, 30));
    send(sell(3, 60));
  }
};
using Engines =
    testing::Types<MatchingEngine<RecordingSink, true>, MatchingEngine<RecordingSink, false>>;
TYPED_TEST_SUITE(AllocationTest, Engines);

using Fills = std::vector<std::pair<OrderId, Quantity>>;

// Worked example from docs/experiments/P14-allocation-policies.md: makers of
// 10, 30 and 60 in arrival order, a taker for 33.
TYPED_TEST(AllocationTest, WorkedExampleFifoFavoursTheEarliest) {
  this->use(kFifo);
  this->level_10_30_60();
  this->send(buy(9, 33));
  EXPECT_EQ(this->fills(), (Fills{{1, 10}, {2, 23}}));
}
TYPED_TEST(AllocationTest, WorkedExampleProRataFavoursTheLargest) {
  this->use(kProRata);
  this->level_10_30_60();
  this->send(buy(9, 33));
  // Floors 3, 9 and 19 leave 2 lots, given one each in time priority.
  EXPECT_EQ(this->fills(), (Fills{{1, 4}, {2, 10}, {3, 19}}));
  EXPECT_EQ(this->sink.events.back(), Event(BookUpdate{1, Side::Sell, 100, 67, 100, 67}));
}
TYPED_TEST(AllocationTest, WorkedExampleSplitBalancesBoth) {
  this->use(kSplit40);
  this->level_10_30_60();
  this->send(buy(9, 33));
  // FIFO part: floor(33 * 40%) = 13 -> 10 to A, 3 to B. Pro-rata part: 20 over
  // the remaining 0, 27 and 60 -> floors 0, 6, 13, leftover 1 to B (A is full).
  EXPECT_EQ(this->fills(), (Fills{{1, 10}, {2, 10}, {3, 13}}));
}

// Done when: no maker receives more than it shows, and allocated lots sum to
// the executable quantity.
TYPED_TEST(AllocationTest, RandomLevelsNeverOverAllocateAndSumExactly) {
  std::mt19937_64 rng(1414);
  OrderId next = 1;
  for (auto policy : {kProRata, kSplit40, Allocation{Allocation::Kind::Split, 75}}) {
    this->use(policy);
    for (int round = 0; round < 300; ++round) {
      std::map<OrderId, Quantity> visible;
      const auto makers = 1 + rng() % 12;
      std::uint64_t total = 0;
      for (std::size_t i = 0; i < makers; ++i) {
        const auto qty = static_cast<Quantity>(1 + rng() % 500);
        visible[next] = qty;
        total += qty;
        this->send(sell(next++, qty));
      }
      const auto want = static_cast<Quantity>(1 + rng() % (total + 50));
      this->send(buy(next++, want));
      std::uint64_t got = 0;
      for (auto [maker, qty] : this->fills()) {
        EXPECT_LE(qty, visible.at(maker));
        got += qty;
      }
      EXPECT_EQ(got, std::min<std::uint64_t>(want, total));
      for (auto [id, qty] : visible)
        if (this->engine.find(id)) this->send(CancelOrder{id, 1});
      ASSERT_EQ(this->engine.size(), 0U);
    }
  }
}

TYPED_TEST(AllocationTest, CancelOldestRemovesOwnOrdersBeforeSharing) {
  this->use(kProRata);
  this->send(sell(1, 10, 9));
  this->send(sell(2, 30));
  this->send(sell(3, 60, 9));
  auto taker = buy(4, 20);
  taker.stp = Stp::CancelOldest;
  this->send(taker);
  EXPECT_EQ(this->sink.events[1], Event(Cancelled{1, 1, 10, Reason::SelfTrade}));
  EXPECT_EQ(this->fills(), (Fills{{2, 20}}));
  EXPECT_FALSE(this->engine.find(3));
}

TYPED_TEST(AllocationTest, CancelNewestStopsBeforeALevelWithAnOwnOrder) {
  this->use(kProRata);
  this->send(sell(1, 10));
  auto own = sell(2, 30, 9);
  own.price = 101;
  this->send(own);
  auto taker = buy(3, 20);
  taker.price = 101;
  taker.stp = Stp::CancelNewest;
  this->send(taker);
  EXPECT_EQ(this->fills(), (Fills{{1, 10}}));
  EXPECT_EQ(this->sink.events.back(), Event(Cancelled{3, 1, 10, Reason::SelfTrade}));
  EXPECT_TRUE(this->engine.find(2));
}

TYPED_TEST(AllocationTest, IcebergsShareByVisibleQuantityAndRefresh) {
  this->use(kProRata);
  this->send(sell(1, 1000, 0, 50));  // Shows 50 of 1000.
  this->send(sell(2, 50));
  this->send(buy(3, 40));
  EXPECT_EQ(this->fills(), (Fills{{1, 20}, {2, 20}}));
  this->send(buy(4, 80));  // Clears the level's 60 visible, then shares the refresh.
  EXPECT_EQ(this->fills(), (Fills{{1, 30}, {2, 30}, {1, 20}}));
  EXPECT_EQ(this->engine.find(1)->qty, 930U);
}

TYPED_TEST(AllocationTest, FillOrKillCountsEveryShareableUnit) {
  this->use(kSplit40);
  this->send(sell(1, 300, 0, 20));
  this->send(sell(2, 40));
  auto fok = buy(3, 340);
  fok.tif = TimeInForce::FOK;
  this->send(fok);
  EXPECT_EQ(this->sink.events.front(), Event(Accepted{3, 1}));
  EXPECT_EQ(this->engine.size(), 0U);
  this->send(sell(4, 10));
  fok.id = 5;
  fok.qty = 11;
  this->send(fok);
  EXPECT_EQ(this->sink.events, (std::vector<Event>{Rejected{5, 1, Reason::Unfilled}}));
}

TYPED_TEST(AllocationTest, RejectsInvalidPolicies) {
  EXPECT_FALSE(this->engine.set_allocation(0, kProRata));
  EXPECT_FALSE(this->engine.set_allocation(kMaxSymbol + 1, kProRata));
  EXPECT_FALSE(this->engine.set_allocation(1, Allocation{Allocation::Kind::Split, 101}));
  EXPECT_FALSE(this->engine.set_allocation(1, Allocation{Allocation::Kind::ProRata, 5}));
  EXPECT_EQ(this->engine.allocation(1), kFifo);
}
}  // namespace
}  // namespace ome
