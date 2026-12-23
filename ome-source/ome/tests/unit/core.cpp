#include <gtest/gtest.h>

#include "ome/core/matching_engine.hpp"

namespace ome {
namespace {
static_assert(EventSink<RecordingSink>);
static_assert(!EventSink<int>);
NewOrder bid(OrderId id, Price price = 100, Quantity size = 5, Account owner = 0) {
  return {id, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, price, size, owner};
}
NewOrder ask(OrderId id, Price price = 100, Quantity size = 5, Account owner = 0) {
  auto n = bid(id, price, size, owner);
  n.side = Side::Sell;
  return n;
}
class Matching : public testing::Test {
 protected:
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine{sink, 128};
  void send(const Request& req) {
    sink.events.clear();
    engine.process(req);
    ASSERT_TRUE(engine.valid());
  }
  void expect(std::initializer_list<Event> expected) {
    EXPECT_EQ(sink.events, std::vector<Event>(expected));
  }
  void reject(NewOrder n, Reason reason = Reason::Invalid) {
    send(n);
    expect({Rejected{n.id, n.symbol, reason}});
  }
};
TEST_F(Matching, Resting) {
  send(bid(1));
  expect({Accepted{1, 1}, BookUpdate{1, Side::Buy, 100, 5, 100, 5}});
}
TEST_F(Matching, NonCross) {
  send(bid(1));
  send(ask(2, 101));
  EXPECT_EQ(engine.size(), 2U);
}
TEST_F(Matching, RestingPrice) {
  send(ask(1));
  send(bid(2, 110));
  expect({Accepted{2, 1}, Fill{1, 2, 1, 100, 5}, BookUpdate{1, Side::Sell, 100, 0, 0, 0}});
  EXPECT_EQ(engine.size(), 0U);
}
TEST_F(Matching, PartialMaker) {
  send(bid(1));
  send(ask(2, 99, 2));
  expect({Accepted{2, 1}, Fill{1, 2, 1, 100, 2}, BookUpdate{1, Side::Buy, 100, 3, 100, 3}});
  EXPECT_EQ(engine.find(1), bid(1, 100, 3));
}
TEST_F(Matching, PartialTaker) {
  send(bid(1));
  send(ask(2, 99, 7));
  EXPECT_EQ(engine.find(2), ask(2, 99, 2));
  EXPECT_FALSE(engine.find(1));
}
TEST_F(Matching, Fifo) {
  send(bid(1));
  send(bid(2));
  send(ask(3, 99, 7));
  expect({Accepted{3, 1}, Fill{1, 3, 1, 100, 5}, BookUpdate{1, Side::Buy, 100, 5, 100, 5},
          Fill{2, 3, 1, 100, 2}, BookUpdate{1, Side::Buy, 100, 3, 100, 3}});
}
TEST_F(Matching, PriceBeforeTime) {
  send(bid(1));
  send(bid(2, 101));
  send(ask(3));
  EXPECT_FALSE(engine.find(2));
  EXPECT_TRUE(engine.find(1));
}
TEST_F(Matching, CancelMiddle) {
  send(bid(1));
  send(bid(2));
  send(bid(3));
  send(CancelOrder{2, 1});
  expect({Cancelled{2, 1, 5, Reason::User}, BookUpdate{1, Side::Buy, 100, 10, 100, 10}});
  send(ask(4, 100, 6));
  EXPECT_EQ(engine.find(3), bid(3, 100, 4));
}
TEST_F(Matching, CancelBest) {
  send(ask(1, 120));
  send(ask(2));
  send(CancelOrder{2, 1});
  expect({Cancelled{2, 1, 5, Reason::User}, BookUpdate{1, Side::Sell, 100, 0, 120, 5}});
}
TEST_F(Matching, UnknownCancel) {
  send(CancelOrder{1, 1});
  expect({Rejected{1, 1, Reason::Unknown}});
}
TEST_F(Matching, IdReusableAfterCancel) {
  send(bid(1));
  send(CancelOrder{1, 1});
  send(ask(1));
  EXPECT_EQ(engine.find(1), ask(1));
}
TEST_F(Matching, WrongAccount) {
  send(bid(1));
  send(CancelOrder{1, 1, 2});
  expect({Rejected{1, 1, Reason::Unauthorized}});
  send(ModifyOrder{1, 1, 98, 4, 2});
  expect({Rejected{1, 1, Reason::Unauthorized}});
  EXPECT_EQ(engine.find(1), bid(1));
}
TEST_F(Matching, DuplicateAcrossSymbols) {
  send(bid(1));
  auto other = ask(1);
  other.symbol = 2;
  reject(other, Reason::Duplicate);
}
TEST_F(Matching, SeparateSymbols) {
  send(bid(1));
  auto other = ask(2);
  other.symbol = kMaxSymbol;
  send(other);
  EXPECT_EQ(engine.size(), 2U);
  send(CancelOrder{1, kMaxSymbol});
  expect({Rejected{1, kMaxSymbol, Reason::Unknown}});
}
TEST_F(Matching, MarketNeverRests) {
  auto market = bid(1);
  market.type = OrderType::Market;
  send(market);
  expect({Accepted{1, 1}, Cancelled{1, 1, 5, Reason::Unfilled}});
}
TEST_F(Matching, ImmediateOrCancel) {
  send(ask(1, 100, 2));
  send(ask(2, 101));
  auto ioc = bid(3);
  ioc.tif = TimeInForce::IOC;
  send(ioc);
  expect({Accepted{3, 1}, Fill{1, 3, 1, 100, 2}, BookUpdate{1, Side::Sell, 100, 0, 101, 5},
          Cancelled{3, 1, 3, Reason::Unfilled}});
}
TEST_F(Matching, FokRejectAtomic) {
  send(ask(1, 100, 2));
  send(ask(2, 101, 3));
  auto f = bid(3);
  f.tif = TimeInForce::FOK;
  const auto before = engine.snapshot();
  reject(f, Reason::Unfilled);
  EXPECT_EQ(before, engine.snapshot());
}
TEST_F(Matching, FokAcrossLevels) {
  send(ask(1, 100, 2));
  send(ask(2, 101, 3));
  auto f = bid(3, 101);
  f.tif = TimeInForce::FOK;
  send(f);
  EXPECT_EQ(engine.size(), 0U);
  EXPECT_EQ(sink.events.size(), 5U);
}
TEST_F(Matching, ModifyReductionKeepsTime) {
  send(bid(1));
  send(bid(2));
  send(ModifyOrder{1, 1, 100, 3});
  expect({Modified{1, 1, 100, 3}, BookUpdate{1, Side::Buy, 100, 8, 100, 8}});
  send(ask(3, 100, 3));
  EXPECT_FALSE(engine.find(1));
}
TEST_F(Matching, ModifyIncreaseLosesTime) {
  send(bid(1));
  send(bid(2));
  send(ModifyOrder{1, 1, 100, 7});
  expect({Modified{1, 1, 100, 7}, BookUpdate{1, Side::Buy, 100, 5, 100, 5},
          BookUpdate{1, Side::Buy, 100, 12, 100, 12}});
  send(ask(3));
  EXPECT_FALSE(engine.find(2));
}
TEST_F(Matching, ModifyCross) {
  send(bid(1));
  send(ask(2, 101));
  send(ModifyOrder{1, 1, 102, 5});
  expect({Modified{1, 1, 102, 5}, BookUpdate{1, Side::Buy, 100, 0, 0, 0},
          Fill{2, 1, 1, 101, 5}, BookUpdate{1, Side::Sell, 101, 0, 0, 0}});
}
TEST_F(Matching, ModifyInvalidRetainsOrder) {
  send(bid(1));
  send(ModifyOrder{1, 1, 99, 0});
  expect({Rejected{1, 1, Reason::Invalid}});
  EXPECT_EQ(engine.find(1), bid(1));
}
TEST_F(Matching, PreventNewest) {
  send(ask(1));
  auto n = bid(2);
  n.stp = Stp::CancelNewest;
  send(n);
  expect({Accepted{2, 1}, Cancelled{2, 1, 5, Reason::SelfTrade}});
  EXPECT_TRUE(engine.find(1));
}
TEST_F(Matching, PreventOldest) {
  send(ask(1));
  auto n = bid(2);
  n.stp = Stp::CancelOldest;
  send(n);
  expect({Accepted{2, 1}, Cancelled{1, 1, 5, Reason::SelfTrade},
          BookUpdate{1, Side::Sell, 100, 0, 0, 0}, BookUpdate{1, Side::Buy, 100, 5, 100, 5}});
}
TEST_F(Matching, FokSelfTrade) {
  send(ask(1));
  send(ask(2, 100, 5, 1));
  auto n = bid(3);
  n.tif = TimeInForce::FOK;
  n.stp = Stp::CancelNewest;
  reject(n, Reason::Unfilled);
  EXPECT_EQ(engine.size(), 2U);
  n.stp = Stp::CancelOldest;
  send(n);
  EXPECT_EQ(engine.size(), 0U);
}
TEST_F(Matching, PriceBounds) {
  reject(bid(1, -1));
  reject(bid(1, 0));
  reject(bid(1, kMaxPrice + 1));
}
TEST_F(Matching, RejectZero) {
  reject(bid(0));
  reject(bid(1, 10, 0));
  auto n = bid(1);
  n.symbol = 0;
  reject(n);
}
TEST_F(Matching, InvalidEnum) {
  auto n = bid(1);
  n.side = static_cast<Side>(2);
  reject(n);
}
TEST_F(Matching, WideLevelTotal) {
  send(bid(1, 1, UINT32_MAX));
  send(bid(2, 1, UINT32_MAX));
  EXPECT_EQ(std::get<BookUpdate>(sink.events.back()).total, 2ULL * UINT32_MAX);
}
TEST_F(Matching, SparseLevels) {
  for (Price p : {1, 63, 64, 65, 4095, 4096, 8191, 8192, 65535}) send(ask(p, p, 1));
  auto n = bid(100, 65535, 9);
  n.tif = TimeInForce::FOK;
  send(n);
  EXPECT_EQ(engine.size(), 0U);
  EXPECT_EQ(sink.events.size(), 19U);
}
TEST_F(Matching, BatchAndCapacity) {
  MatchingEngine<RecordingSink> one(sink, 1);
  std::array<Request, 2> batch{bid(1), bid(2)};
  one.process(batch);
  EXPECT_EQ(sink.events.back(), Event(Rejected{2, 1, Reason::Capacity}));
  EXPECT_TRUE(one.valid());
}
}  // namespace
}  // namespace ome
