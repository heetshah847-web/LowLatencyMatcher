#include <gtest/gtest.h>

#include <vector>

#include "ome/core/matching_engine.hpp"

namespace ome {
namespace {
NewOrder order(OrderId id, Side side, Price price, Quantity qty, Quantity peak = 0,
               Account owner = 0) {
  return {id, 1, side, OrderType::Limit, TimeInForce::GTC, price, qty, owner, Stp::None, peak};
}
NewOrder taker(OrderId id, Side side, Price price, Quantity qty, Account owner = 0) {
  auto n = order(id, side, price, qty, 0, owner);
  n.tif = TimeInForce::IOC;
  return n;
}

template <class Engine>
class Iceberg : public testing::Test {
 protected:
  RecordingSink sink;
  Engine engine{sink, 256};
  void send(const Request& request) {
    sink.events.clear();
    engine.process(request);
    ASSERT_TRUE(engine.valid());
  }
  void expect(std::initializer_list<Event> expected) {
    EXPECT_EQ(sink.events, std::vector<Event>(expected));
  }
  Quantity open(OrderId id) { return engine.find(id) ? engine.find(id)->qty : 0; }
};
using Engines =
    testing::Types<MatchingEngine<RecordingSink, true>, MatchingEngine<RecordingSink, false>>;
TYPED_TEST_SUITE(Iceberg, Engines);

// Done when: a 10,000-unit order with a 100-unit peak never displays more than 100.
TYPED_TEST(Iceberg, NeverDisplaysMoreThanThePeak) {
  this->send(order(1, Side::Sell, 100, 10000, 100));
  this->expect({Accepted{1, 1}, BookUpdate{1, Side::Sell, 100, 100, 100, 100}});
  EXPECT_EQ(this->open(1), 10000U);
  Quantity filled = 0;
  for (OrderId id = 2; id <= 201; ++id) {
    this->send(taker(id, Side::Buy, 100, 50));
    for (const auto& event : this->sink.events) {
      if (const auto* fill = std::get_if<Fill>(&event)) filled += fill->qty;
      if (const auto* update = std::get_if<BookUpdate>(&event)) {
        EXPECT_LE(update->total, 100U);
        EXPECT_LE(update->best_total, 100U);
      }
    }
  }
  EXPECT_EQ(filled, 10000U);
  EXPECT_EQ(this->engine.size(), 0U);
}

// Done when: an intervening order fills in the documented order. A refreshed
// slice joins the back of the queue, behind orders that arrived meanwhile.
TYPED_TEST(Iceberg, RefreshedSliceLosesTimePriority) {
  this->send(order(1, Side::Sell, 100, 250, 100));
  this->send(order(2, Side::Sell, 100, 50));
  this->send(order(3, Side::Buy, 100, 200));
  this->expect({Accepted{3, 1}, Fill{1, 3, 1, 100, 100},
                BookUpdate{1, Side::Sell, 100, 150, 100, 150}, Fill{2, 3, 1, 100, 50},
                BookUpdate{1, Side::Sell, 100, 100, 100, 100}, Fill{1, 3, 1, 100, 50},
                BookUpdate{1, Side::Sell, 100, 50, 100, 50}});
  const auto resting = this->engine.snapshot();
  ASSERT_EQ(resting.size(), 1U);
  EXPECT_EQ(resting[0].order, order(1, Side::Sell, 100, 100, 100));
  EXPECT_EQ(resting[0].shown, 50U);
}

// Done when: cancellations release the entire residual, hidden part included.
TYPED_TEST(Iceberg, CancelReleasesTheWholeResidual) {
  this->send(order(1, Side::Sell, 100, 10000, 100));
  this->send(taker(2, Side::Buy, 100, 30));
  this->send(CancelOrder{1, 1});
  this->expect({Cancelled{1, 1, 9970, Reason::User}, BookUpdate{1, Side::Sell, 100, 0, 0, 0}});
  EXPECT_EQ(this->engine.size(), 0U);
}

TYPED_TEST(Iceberg, AggressiveIcebergTradesItsFullSizeThenRestsASlice) {
  this->send(order(1, Side::Sell, 100, 300));
  this->send(order(2, Side::Buy, 100, 1000, 100));
  this->expect({Accepted{2, 1}, Fill{1, 2, 1, 100, 300},
                BookUpdate{1, Side::Sell, 100, 0, 0, 0},
                BookUpdate{1, Side::Buy, 100, 100, 100, 100}});
  EXPECT_EQ(this->open(2), 700U);
}

TYPED_TEST(Iceberg, ReductionCutsTheHiddenReserveFirstAndKeepsPriority) {
  this->send(order(1, Side::Buy, 100, 500, 100));
  this->send(order(2, Side::Buy, 100, 5));
  this->send(ModifyOrder{1, 1, 100, 150});
  this->expect({Modified{1, 1, 100, 150}, BookUpdate{1, Side::Buy, 100, 105, 100, 105}});
  this->send(ModifyOrder{1, 1, 100, 60});
  this->expect({Modified{1, 1, 100, 60}, BookUpdate{1, Side::Buy, 100, 65, 100, 65}});
  this->send(taker(3, Side::Sell, 100, 60));
  this->expect(
      {Accepted{3, 1}, Fill{1, 3, 1, 100, 60}, BookUpdate{1, Side::Buy, 100, 5, 100, 5}});
  EXPECT_EQ(this->open(2), 5U);
}

TYPED_TEST(Iceberg, IncreaseRequeuesWithAFreshSlice) {
  this->send(order(1, Side::Buy, 100, 150, 100));
  this->send(order(2, Side::Buy, 100, 5));
  this->send(ModifyOrder{1, 1, 100, 300});
  this->expect({Modified{1, 1, 100, 300}, BookUpdate{1, Side::Buy, 100, 5, 100, 5},
                BookUpdate{1, Side::Buy, 100, 105, 100, 105}});
  this->send(taker(3, Side::Sell, 100, 5));
  EXPECT_EQ(this->open(2), 0U);
  EXPECT_EQ(this->open(1), 300U);
}

TYPED_TEST(Iceberg, FillOrKillCountsHiddenQuantity) {
  this->send(order(1, Side::Sell, 100, 500, 100));
  auto fok = order(2, Side::Buy, 100, 300);
  fok.tif = TimeInForce::FOK;
  this->send(fok);
  EXPECT_EQ(this->sink.events.front(), Event(Accepted{2, 1}));
  EXPECT_EQ(this->open(1), 200U);
  fok.id = 3;
  fok.qty = 201;
  const auto before = this->engine.snapshot();
  this->send(fok);
  this->expect({Rejected{3, 1, Reason::Unfilled}});
  EXPECT_EQ(this->engine.snapshot(), before);
}

// The iceberg's first slice fills, then it rotates behind the taker's own
// order. With CancelNewest that stops the taker after 10 units, so a FOK for
// 50 must be rejected even though 110 units rest at the price.
TYPED_TEST(Iceberg, FillOrKillWithSelfTradePreventionFollowsTheRotation) {
  this->send(order(1, Side::Sell, 100, 100, 10, 1));
  this->send(order(2, Side::Sell, 100, 10, 0, 2));
  auto fok = order(3, Side::Buy, 100, 50, 0, 2);
  fok.tif = TimeInForce::FOK;
  fok.stp = Stp::CancelNewest;
  const auto before = this->engine.snapshot();
  this->send(fok);
  this->expect({Rejected{3, 1, Reason::Unfilled}});
  EXPECT_EQ(this->engine.snapshot(), before);

  // CancelOldest removes the self order instead, and the iceberg supplies 50.
  fok.id = 4;
  fok.stp = Stp::CancelOldest;
  this->send(fok);
  EXPECT_EQ(this->sink.events.front(), Event(Accepted{4, 1}));
  EXPECT_EQ(this->open(2), 0U);
  EXPECT_EQ(this->open(1), 50U);
}

TYPED_TEST(Iceberg, RejectsIcebergsThatCannotRestOrRefreshTooOften) {
  auto market = order(1, Side::Buy, 100, 50, 10);
  market.type = OrderType::Market;
  auto ioc = order(2, Side::Buy, 100, 50, 10);
  ioc.tif = TimeInForce::IOC;
  auto fok = order(3, Side::Buy, 100, 50, 10);
  fok.tif = TimeInForce::FOK;
  const auto too_many = order(4, Side::Buy, 100, kMaxIcebergSlices + 1, 1);
  for (const auto& n : {market, ioc, fok, too_many}) {
    this->send(n);
    this->expect({Rejected{n.id, 1, Reason::Invalid}});
  }
  this->send(order(5, Side::Buy, 100, kMaxIcebergSlices, 1));
  EXPECT_EQ(this->sink.events.front(), Event(Accepted{5, 1}));
  this->send(ModifyOrder{5, 1, 100, kMaxIcebergSlices + 1});
  this->expect({Rejected{5, 1, Reason::Invalid}});
  EXPECT_EQ(this->open(5), kMaxIcebergSlices);
}

TYPED_TEST(Iceberg, RestoreRebuildsVisibleAndHiddenState) {
  this->send(order(1, Side::Sell, 100, 1000, 100, 7));
  this->send(order(2, Side::Sell, 100, 40));
  this->send(order(3, Side::Buy, 90, 25));
  // 100 from the first slice, 40 from order 2, then 20 of the refreshed slice:
  // the iceberg is left showing 80 with 800 hidden.
  this->send(taker(4, Side::Buy, 100, 160));
  const auto saved = this->engine.snapshot();
  ASSERT_EQ(saved.size(), 2U);

  RecordingSink copy_sink;
  TypeParam copy(copy_sink, 256);
  for (const auto& record : saved) ASSERT_TRUE(copy.restore(record));
  EXPECT_TRUE(copy_sink.events.empty());
  EXPECT_EQ(copy.snapshot(), saved);
  EXPECT_TRUE(copy.valid());

  this->send(taker(5, Side::Buy, 100, 500));
  copy.process(taker(5, Side::Buy, 100, 500));
  EXPECT_EQ(copy_sink.events, this->sink.events);
  EXPECT_EQ(copy.snapshot(), this->engine.snapshot());

  // Records that could not have come from a valid book are refused.
  auto duplicate = saved.back();
  EXPECT_FALSE(copy.restore(duplicate));
  RestingOrder crossing{order(9, Side::Buy, 100, 10), 10};
  EXPECT_FALSE(copy.restore(crossing));
  RestingOrder overshown{order(10, Side::Buy, 50, 300, 100), 101};
  EXPECT_FALSE(copy.restore(overshown));
  RestingOrder partial_plain{order(11, Side::Buy, 50, 300), 200};
  EXPECT_FALSE(copy.restore(partial_plain));
  EXPECT_TRUE(copy.valid());
}
}  // namespace
}  // namespace ome
