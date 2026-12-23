#include <gtest/gtest.h>

#include <random>
#include <vector>

#include "ome/core/matching_engine.hpp"

namespace ome {
namespace {
NewOrder limit(OrderId id, Side side, Price price, Quantity qty, Quantity peak = 0) {
  return {id, 1, side, OrderType::Limit, TimeInForce::GTC, price, qty, 0, Stp::None, peak};
}
NewOrder bid(OrderId id, Price price, Quantity qty, Quantity peak = 0) {
  return limit(id, Side::Buy, price, qty, peak);
}
NewOrder ask(OrderId id, Price price, Quantity qty, Quantity peak = 0) {
  return limit(id, Side::Sell, price, qty, peak);
}

template <class Engine>
class AuctionTest : public testing::Test {
 protected:
  RecordingSink sink;
  Engine engine{sink, 512};
  void SetUp() override { ASSERT_TRUE(engine.start_auction(1)); }
  void send(const Request& request) {
    sink.events.clear();
    engine.process(request);
    ASSERT_TRUE(engine.valid());
  }
  std::vector<Fill> fills() const {
    std::vector<Fill> out;
    for (const auto& e : sink.events)
      if (const auto* f = std::get_if<Fill>(&e)) out.push_back(*f);
    return out;
  }
  Clearing uncross(Price reference) {
    sink.events.clear();
    auto result = engine.uncross(1, reference);
    EXPECT_TRUE(result);
    EXPECT_TRUE(engine.valid());
    return result.value_or(Clearing{});
  }
};
using Engines =
    testing::Types<MatchingEngine<RecordingSink, true>, MatchingEngine<RecordingSink, false>>;
TYPED_TEST_SUITE(AuctionTest, Engines);

TYPED_TEST(AuctionTest, CallPhaseRestsCrossingOrdersWithoutTrading) {
  this->send(bid(1, 105, 10));
  this->send(ask(2, 95, 10));
  EXPECT_TRUE(this->fills().empty());
  EXPECT_EQ(this->sink.events.back(), Event(BookUpdate{1, Side::Sell, 95, 10, 95, 10}));
  EXPECT_EQ(this->engine.size(), 2u);
  EXPECT_EQ(this->engine.phase(1), Phase::Auction);
  // Other symbols keep trading continuously.
  EXPECT_EQ(this->engine.phase(2), Phase::Continuous);
}

TYPED_TEST(AuctionTest, OnlyGtcLimitsMayJoinTheCall) {
  auto market = bid(1, 0, 5);
  market.type = OrderType::Market;
  auto ioc = bid(2, 100, 5);
  ioc.tif = TimeInForce::IOC;
  auto fok = bid(3, 100, 5);
  fok.tif = TimeInForce::FOK;
  for (const auto& order : {market, ioc, fok}) {
    this->send(order);
    EXPECT_EQ(this->sink.events, (std::vector<Event>{Rejected{order.id, 1, Reason::Phase}}));
  }
}

TYPED_TEST(AuctionTest, ModifyRepricesWithoutMatchingAndCancelWorks) {
  this->send(bid(1, 90, 10));
  this->send(ask(2, 100, 10));
  this->send(ModifyOrder{1, 1, 110, 10, 0});
  EXPECT_TRUE(this->fills().empty());
  this->send(CancelOrder{2, 1, 0});
  EXPECT_EQ(this->sink.events.front(), Event(Cancelled{2, 1, 10, Reason::User}));
}

// Worked example from docs/experiments/P15-auctions.md.
//   bids: 1) 101 x 30, 2) 100 x 20      asks: 3) 99 x 10, 4) 100 x 25, 5) 101 x 20
//   price:      99   100   101
//   buy  >= p:  50    50    30
//   sell <= p:  10    35    55
//   volume:     10    35    30   -> 100 clears 35, 15 more bought than sold.
TYPED_TEST(AuctionTest, WorkedExampleClearsAtTheMaximumVolumePrice) {
  this->send(bid(1, 101, 30));
  this->send(bid(2, 100, 20));
  this->send(ask(3, 99, 10));
  this->send(ask(4, 100, 25));
  this->send(ask(5, 101, 20));
  EXPECT_EQ(this->engine.indicative(1, 0), (Clearing{100, 35, 15}));
  EXPECT_EQ(this->uncross(0), (Clearing{100, 35, 15}));
  EXPECT_EQ(this->fills(),
            (std::vector<Fill>{{1, 3, 1, 100, 10}, {1, 4, 1, 100, 20}, {2, 4, 1, 100, 5}}));
  EXPECT_EQ(this->engine.phase(1), Phase::Continuous);
  EXPECT_EQ(this->engine.find(2)->qty, 15u);
  EXPECT_EQ(this->engine.find(5)->qty, 20u);
  EXPECT_FALSE(this->engine.find(1));
  // Continuous trading resumes: a crossing order now matches immediately.
  this->send(ask(6, 100, 15));
  EXPECT_EQ(this->fills(), (std::vector<Fill>{{2, 6, 1, 100, 15}}));
}

TYPED_TEST(AuctionTest, EqualVolumeIsDecidedBySmallerImbalance) {
  // Volume 10 at 99 and 100; at 98 only 5. Imbalance is 0 at both 99 and 100
  // and the reference picks between them.
  this->send(bid(1, 100, 10));
  this->send(ask(2, 98, 5));
  this->send(ask(3, 99, 5));
  EXPECT_EQ(this->engine.indicative(1, 0), (Clearing{99, 10, 0}));
  EXPECT_EQ(this->engine.indicative(1, 100), (Clearing{100, 10, 0}));
  // Another ask at 100 keeps volume 10 there but leaves 5 unsold, so 99 wins
  // even though the reference is 100.
  this->send(ask(4, 100, 5));
  EXPECT_EQ(this->engine.indicative(1, 100), (Clearing{99, 10, 0}));
}

TYPED_TEST(AuctionTest, ReferencePriceChoosesInsideAFlatRange) {
  this->send(bid(1, 105, 10));
  this->send(ask(2, 95, 10));
  // Every price from 95 to 105 clears 10 with no imbalance.
  EXPECT_EQ(this->engine.indicative(1, 100).price, 100);
  EXPECT_EQ(this->engine.indicative(1, 0).price, 95);
  EXPECT_EQ(this->engine.indicative(1, kMaxPrice).price, 105);
  EXPECT_EQ(this->uncross(102), (Clearing{102, 10, 0}));
  EXPECT_EQ(this->fills(), (std::vector<Fill>{{1, 2, 1, 102, 10}}));
}

TYPED_TEST(AuctionTest, EmptyOrUncrossedBooksTradeNothing) {
  EXPECT_EQ(this->uncross(100), Clearing{});
  ASSERT_TRUE(this->engine.start_auction(1));
  this->send(bid(1, 99, 10));
  EXPECT_EQ(this->uncross(100), Clearing{});
  ASSERT_TRUE(this->engine.start_auction(1));
  this->send(ask(2, 100, 10));
  EXPECT_EQ(this->uncross(100), Clearing{});
  EXPECT_EQ(this->sink.events,
            (std::vector<Event>{PhaseChanged{1, Phase::Continuous, 0, 0, 0}}));
  EXPECT_EQ(this->engine.size(), 2u);
}

TYPED_TEST(AuctionTest, UnbalancedBookLeavesTheSurplusResting) {
  this->send(bid(1, 100, 100));
  this->send(ask(2, 100, 10));
  EXPECT_EQ(this->uncross(0), (Clearing{100, 10, 90}));
  EXPECT_EQ(this->engine.find(1)->qty, 90u);
}

TYPED_TEST(AuctionTest, HiddenIcebergQuantityTakesPart) {
  this->send(bid(1, 100, 50, 10));
  this->send(bid(2, 100, 5));
  this->send(ask(3, 100, 40));
  EXPECT_EQ(this->engine.indicative(1, 0), (Clearing{100, 40, 15}));
  EXPECT_EQ(this->uncross(0).volume, 40u);
  // The iceberg's first slice trades, then its refresh goes behind order 2.
  // A refreshed slice is newer than the ask, so the ask becomes the maker.
  EXPECT_EQ(this->fills(), (std::vector<Fill>{{1, 3, 1, 100, 10},
                                              {2, 3, 1, 100, 5},
                                              {3, 1, 1, 100, 10},
                                              {3, 1, 1, 100, 10},
                                              {3, 1, 1, 100, 5}}));
  EXPECT_EQ(this->engine.find(1)->qty, 15u);
}

TYPED_TEST(AuctionTest, PhaseTransitionsAreChecked) {
  EXPECT_FALSE(this->engine.start_auction(1));
  EXPECT_FALSE(this->engine.start_auction(0));
  EXPECT_FALSE(this->engine.start_auction(kMaxSymbol + 1));
  EXPECT_FALSE(this->engine.uncross(1, -1));
  EXPECT_FALSE(this->engine.uncross(1, kMaxPrice + 1));
  EXPECT_FALSE(this->engine.uncross(2, 0));
  EXPECT_TRUE(this->engine.uncross(1, 0));
  EXPECT_FALSE(this->engine.uncross(1, 0));
}

// The request form: PhaseChanged first (with the clearing result), then the
// uncross fills and book updates, so a client sees the auction print before
// the executions it explains.
TYPED_TEST(AuctionTest, SetPhaseReportsTheClearingBeforeTheFills) {
  this->send(bid(1, 101, 30));
  this->send(ask(2, 99, 10));
  this->send(SetPhase{1, Phase::Continuous, 100});
  EXPECT_EQ(this->sink.events, (std::vector<Event>{
                                   PhaseChanged{1, Phase::Continuous, 100, 10, 20},
                                   Fill{1, 2, 1, 100, 10},
                                   BookUpdate{1, Side::Buy, 101, 20, 101, 20},
                                   BookUpdate{1, Side::Sell, 99, 0, 0, 0},
                               }));
  EXPECT_EQ(this->engine.phase(1), Phase::Continuous);
  this->send(SetPhase{1, Phase::Auction, 0});
  EXPECT_EQ(this->sink.events, (std::vector<Event>{PhaseChanged{1, Phase::Auction, 0, 0, 0}}));
  EXPECT_EQ(this->engine.phase(1), Phase::Auction);
}

TYPED_TEST(AuctionTest, SetPhaseRejectsBadOrRedundantRequests) {
  auto rejected = [&](const SetPhase& p, Reason why) {
    this->send(p);
    EXPECT_EQ(this->sink.events, (std::vector<Event>{Rejected{0, p.symbol, why}}));
  };
  rejected({1, Phase::Auction, 0}, Reason::Phase);
  rejected({2, Phase::Continuous, 0}, Reason::Phase);
  rejected({0, Phase::Auction, 0}, Reason::Invalid);
  rejected({kMaxSymbol + 1, Phase::Auction, 0}, Reason::Invalid);
  rejected({1, static_cast<Phase>(2), 0}, Reason::Invalid);
  rejected({1, Phase::Continuous, -1}, Reason::Invalid);
  rejected({1, Phase::Continuous, kMaxPrice + 1}, Reason::Invalid);
  EXPECT_EQ(this->engine.phase(1), Phase::Auction);
  EXPECT_EQ(this->engine.phase(2), Phase::Continuous);
}

TYPED_TEST(AuctionTest, RestoreAcceptsACrossedBookOnlyDuringTheCall) {
  RestingOrder high{bid(1, 105, 10), 10}, low{ask(2, 95, 10), 10};
  EXPECT_TRUE(this->engine.restore(high));
  EXPECT_TRUE(this->engine.restore(low));
  EXPECT_TRUE(this->engine.valid());
  RecordingSink other;
  TypeParam continuous(other, 16);
  EXPECT_TRUE(continuous.restore(high));
  EXPECT_FALSE(continuous.restore(low));
}

// The slow, exhaustive calculation: every tick, every order, the same four
// rules. Prices stay in 90-110 and references in 0-255, so no tick above 255
// can win (volume is zero outside the crossing range).
Clearing exhaustive(const std::vector<RestingOrder>& book, Price reference) {
  Clearing best{};
  std::uint64_t best_gap = 0;
  Price best_distance = 0;
  for (Price p = 1; p <= 255; ++p) {
    std::uint64_t buy = 0, sell = 0;
    for (const auto& [o, shown] : book) {
      if (o.side == Side::Buy && o.price >= p) buy += o.qty;
      if (o.side == Side::Sell && o.price <= p) sell += o.qty;
    }
    const auto volume = std::min(buy, sell);
    if (!volume) continue;
    const auto gap = buy > sell ? buy - sell : sell - buy;
    const auto distance = p > reference ? p - reference : reference - p;
    const bool better = !best.price || volume > best.volume ||
                        (volume == best.volume &&
                         (gap < best_gap || (gap == best_gap && distance < best_distance)));
    if (!better) continue;
    best = {p, volume, static_cast<std::int64_t>(buy) - static_cast<std::int64_t>(sell)};
    best_gap = gap;
    best_distance = distance;
  }
  return best;
}

// Done when: the exhaustive calculation agrees on price, volume and residuals
// for ties, empty sides and unbalanced books.
TYPED_TEST(AuctionTest, AgreesWithTheExhaustiveCalculation) {
  std::mt19937_64 rng(1515);
  std::uniform_int_distribution<int> count(0, 12), price(90, 110), qty(1, 30), coin(0, 3);
  std::uniform_int_distribution<Price> reference(0, 255);
  OrderId next = 1;
  for (int trial = 0; trial < 400; ++trial) {
    if (this->engine.phase(1) == Phase::Continuous) {
      ASSERT_TRUE(this->engine.start_auction(1));
    }
    // Sides may be empty, lopsided or flat; a quarter of orders are icebergs.
    for (auto side : {Side::Buy, Side::Sell})
      for (int n = count(rng); n > 0; --n) {
        const auto q = static_cast<Quantity>(qty(rng));
        this->send(limit(next++, side, price(rng), q,
                         coin(rng) == 0 ? static_cast<Quantity>(1 + q / 4) : 0));
      }
    const auto before = this->engine.snapshot();
    const auto ref = reference(rng);
    const auto expected = exhaustive(before, ref);
    ASSERT_EQ(this->engine.indicative(1, ref), expected) << "trial " << trial;
    ASSERT_EQ(this->uncross(ref), expected);
    // Residuals: every fill at the clearing price, each side loses exactly
    // the volume, and the book left behind does not cross.
    std::uint64_t traded = 0;
    for (const auto& f : this->fills()) {
      ASSERT_EQ(f.price, expected.price);
      traded += f.qty;
    }
    ASSERT_EQ(traded, expected.volume);
    std::uint64_t bids_before = 0, asks_before = 0, bids_after = 0, asks_after = 0;
    Price best_bid = 0, best_ask = kMaxPrice + 1;
    for (const auto& [o, shown] : before)
      (o.side == Side::Buy ? bids_before : asks_before) += o.qty;
    for (const auto& [o, shown] : this->engine.snapshot()) {
      if (o.side == Side::Buy) {
        bids_after += o.qty;
        best_bid = std::max(best_bid, o.price);
      } else {
        asks_after += o.qty;
        best_ask = std::min(best_ask, o.price);
      }
    }
    ASSERT_EQ(bids_before - bids_after, expected.volume);
    ASSERT_EQ(asks_before - asks_after, expected.volume);
    ASSERT_LT(best_bid, best_ask);
    // Keep the book small: clear it out every few trials.
    if (trial % 4 == 3) {
      for (const auto& [o, shown] : this->engine.snapshot())
        this->send(CancelOrder{o.id, 1, 0});
    }
  }
}
}  // namespace
}  // namespace ome
