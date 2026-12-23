#include "ome/core/order_book.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace ome {
namespace {

using namespace ome::literals;

constexpr SymbolId kSym = 1_sym;
constexpr AccountId kAcct = 1_acct;

class OrderBookTest : public ::testing::Test {
 protected:
  AddResult limit(OrderId id, Side side, Price price, Quantity qty,
                  TimeInForce tif = TimeInForce::GTC) {
    return book.add(
        {id, kAcct, kSym, side, OrderType::Limit, tif, price, qty}, fills);
  }
  AddResult market(OrderId id, Side side, Quantity qty,
                   TimeInForce tif = TimeInForce::IOC) {
    return book.add(
        {id, kAcct, kSym, side, OrderType::Market, tif, 0_px, qty}, fills);
  }

  static void expect_fill(const Fill& f, OrderId aggressor, OrderId resting,
                          Side aggressor_side, Price price, Quantity qty) {
    EXPECT_EQ(f.symbol, kSym);
    EXPECT_EQ(f.aggressor_id, aggressor);
    EXPECT_EQ(f.resting_id, resting);
    EXPECT_EQ(f.aggressor_side, aggressor_side);
    EXPECT_EQ(f.price, price);
    EXPECT_EQ(f.qty, qty);
  }

  OrderBook book{kSym};
  std::vector<Fill> fills;
};

// ---- resting and best prices ----------------------------------------------

TEST_F(OrderBookTest, EmptyBookHasNoBestPrices) {
  EXPECT_FALSE(book.best_bid().has_value());
  EXPECT_FALSE(book.best_ask().has_value());
  EXPECT_EQ(book.order_count(), 0u);
}

TEST_F(OrderBookTest, NonCrossingLimitOrdersRest) {
  EXPECT_EQ(limit(1_oid, Side::Buy, 99_px, 10_qty),
            (AddResult{OrderStatus::Rested, RejectReason::None, 0_qty, 10_qty}));
  EXPECT_EQ(limit(2_oid, Side::Sell, 101_px, 5_qty).status, OrderStatus::Rested);
  EXPECT_TRUE(fills.empty());
  EXPECT_EQ(book.best_bid(), 99_px);
  EXPECT_EQ(book.best_ask(), 101_px);
  EXPECT_EQ(book.order_count(), 2u);
}

TEST_F(OrderBookTest, BestBidIsHighestAndBestAskIsLowest) {
  limit(1_oid, Side::Buy, 97_px, 1_qty);
  limit(2_oid, Side::Buy, 99_px, 1_qty);
  limit(3_oid, Side::Buy, 98_px, 1_qty);
  limit(4_oid, Side::Sell, 103_px, 1_qty);
  limit(5_oid, Side::Sell, 101_px, 1_qty);
  limit(6_oid, Side::Sell, 102_px, 1_qty);
  EXPECT_EQ(book.best_bid(), 99_px);
  EXPECT_EQ(book.best_ask(), 101_px);
  EXPECT_EQ(book.level_count(Side::Buy), 3u);
  EXPECT_EQ(book.level_count(Side::Sell), 3u);
}

TEST_F(OrderBookTest, SamePriceOrdersAggregateIntoOneLevel) {
  limit(1_oid, Side::Buy, 100_px, 10_qty);
  limit(2_oid, Side::Buy, 100_px, 15_qty);
  EXPECT_EQ(book.level_count(Side::Buy), 1u);
  EXPECT_EQ(book.volume_at(Side::Buy, 100_px), 25_qty);
  EXPECT_EQ(book.volume_at(Side::Buy, 99_px), 0_qty);
}

TEST_F(OrderBookTest, RestingOrdersGetIncreasingSequence) {
  limit(1_oid, Side::Buy, 100_px, 1_qty);
  limit(2_oid, Side::Sell, 105_px, 1_qty);
  ASSERT_NE(book.find(1_oid), nullptr);
  ASSERT_NE(book.find(2_oid), nullptr);
  EXPECT_LT(book.find(1_oid)->seq, book.find(2_oid)->seq);
}

// ---- matching -------------------------------------------------------------

TEST_F(OrderBookTest, CrossingLimitFillsFullyAtRestingPrice) {
  limit(1_oid, Side::Sell, 100_px, 10_qty);
  EXPECT_EQ(limit(2_oid, Side::Buy, 105_px, 10_qty),
            (AddResult{OrderStatus::Filled, RejectReason::None, 10_qty, 0_qty}));
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0], (Fill{kSym, 2_oid, kAcct, 1_oid, kAcct, Side::Buy,
                            100_px, 10_qty, 0_qty, 0_qty}));
  EXPECT_EQ(book.order_count(), 0u);
  EXPECT_FALSE(book.best_ask().has_value());
}

TEST_F(OrderBookTest, SellAggressorTradesAtRestingBidPrice) {
  limit(1_oid, Side::Buy, 100_px, 10_qty);
  limit(2_oid, Side::Sell, 95_px, 10_qty);
  ASSERT_EQ(fills.size(), 1u);
  expect_fill(fills[0], 2_oid, 1_oid, Side::Sell, 100_px, 10_qty);
}

TEST_F(OrderBookTest, PartialFillOfIncomingRestsRemainder) {
  limit(1_oid, Side::Sell, 100_px, 4_qty);
  EXPECT_EQ(limit(2_oid, Side::Buy, 100_px, 10_qty),
            (AddResult{OrderStatus::Rested, RejectReason::None, 4_qty, 6_qty}));
  EXPECT_EQ(book.best_bid(), 100_px);
  EXPECT_EQ(book.volume_at(Side::Buy, 100_px), 6_qty);
  EXPECT_FALSE(book.best_ask().has_value());
  ASSERT_NE(book.find(2_oid), nullptr);
  EXPECT_EQ(book.find(2_oid)->qty, 10_qty);
  EXPECT_EQ(book.find(2_oid)->remaining, 6_qty);
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].aggressor_leaves, 6_qty);
  EXPECT_EQ(fills[0].resting_leaves, 0_qty);
}

TEST_F(OrderBookTest, PartialFillOfRestingOrderKeepsItAtFront) {
  limit(1_oid, Side::Sell, 100_px, 10_qty);
  limit(2_oid, Side::Sell, 100_px, 10_qty);
  limit(3_oid, Side::Buy, 100_px, 3_qty);
  limit(4_oid, Side::Buy, 100_px, 3_qty);
  ASSERT_EQ(fills.size(), 2u);
  EXPECT_EQ(fills[0].resting_id, 1_oid);
  EXPECT_EQ(fills[1].resting_id, 1_oid);
  EXPECT_EQ(fills[1].resting_leaves, 4_qty);
  EXPECT_EQ(book.find(1_oid)->remaining, 4_qty);
  EXPECT_EQ(book.volume_at(Side::Sell, 100_px), 14_qty);
}

TEST_F(OrderBookTest, TimePriorityWithinLevel) {
  limit(1_oid, Side::Sell, 100_px, 5_qty);
  limit(2_oid, Side::Sell, 100_px, 5_qty);
  limit(3_oid, Side::Sell, 100_px, 5_qty);
  limit(4_oid, Side::Buy, 100_px, 12_qty);
  ASSERT_EQ(fills.size(), 3u);
  expect_fill(fills[0], 4_oid, 1_oid, Side::Buy, 100_px, 5_qty);
  expect_fill(fills[1], 4_oid, 2_oid, Side::Buy, 100_px, 5_qty);
  expect_fill(fills[2], 4_oid, 3_oid, Side::Buy, 100_px, 2_qty);
  EXPECT_EQ(book.find(3_oid)->remaining, 3_qty);
}

TEST_F(OrderBookTest, PricePriorityBeatsTimePriority) {
  limit(1_oid, Side::Sell, 102_px, 5_qty);  // earlier but worse price
  limit(2_oid, Side::Sell, 101_px, 5_qty);
  limit(3_oid, Side::Buy, 102_px, 5_qty);
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].resting_id, 2_oid);
  EXPECT_EQ(fills[0].price, 101_px);
}

TEST_F(OrderBookTest, AggressiveLimitSweepsLevelsUpToItsPrice) {
  limit(1_oid, Side::Sell, 100_px, 5_qty);
  limit(2_oid, Side::Sell, 101_px, 5_qty);
  limit(3_oid, Side::Sell, 102_px, 5_qty);
  limit(4_oid, Side::Sell, 103_px, 5_qty);
  EXPECT_EQ(limit(5_oid, Side::Buy, 102_px, 20_qty),
            (AddResult{OrderStatus::Rested, RejectReason::None, 15_qty, 5_qty}));
  ASSERT_EQ(fills.size(), 3u);
  EXPECT_EQ(fills[0].price, 100_px);
  EXPECT_EQ(fills[1].price, 101_px);
  EXPECT_EQ(fills[2].price, 102_px);
  EXPECT_EQ(book.best_bid(), 102_px);
  EXPECT_EQ(book.best_ask(), 103_px);
}

TEST_F(OrderBookTest, NoTradeWhenPricesDoNotCross) {
  limit(1_oid, Side::Sell, 101_px, 5_qty);
  limit(2_oid, Side::Buy, 100_px, 5_qty);
  EXPECT_TRUE(fills.empty());
  EXPECT_EQ(book.order_count(), 2u);
}

TEST_F(OrderBookTest, FillsAreAppendedNotCleared) {
  limit(1_oid, Side::Sell, 100_px, 5_qty);
  fills.push_back({});
  limit(2_oid, Side::Buy, 100_px, 5_qty);
  EXPECT_EQ(fills.size(), 2u);
}

// ---- market orders --------------------------------------------------------

TEST_F(OrderBookTest, MarketOrderSweepsAllLevels) {
  limit(1_oid, Side::Buy, 100_px, 5_qty);
  limit(2_oid, Side::Buy, 99_px, 5_qty);
  limit(3_oid, Side::Buy, 90_px, 5_qty);
  EXPECT_EQ(market(4_oid, Side::Sell, 15_qty),
            (AddResult{OrderStatus::Filled, RejectReason::None, 15_qty, 0_qty}));
  ASSERT_EQ(fills.size(), 3u);
  EXPECT_EQ(fills[2].price, 90_px);
  EXPECT_EQ(book.order_count(), 0u);
}

TEST_F(OrderBookTest, MarketOrderRemainderIsCancelledNotRested) {
  limit(1_oid, Side::Sell, 100_px, 5_qty);
  EXPECT_EQ(market(2_oid, Side::Buy, 8_qty),
            (AddResult{OrderStatus::Cancelled, RejectReason::None, 5_qty, 0_qty}));
  EXPECT_EQ(book.order_count(), 0u);
  EXPECT_FALSE(book.best_bid().has_value());
}

TEST_F(OrderBookTest, MarketOrderIntoEmptyBookIsCancelled) {
  EXPECT_EQ(market(1_oid, Side::Buy, 8_qty).status, OrderStatus::Cancelled);
  EXPECT_TRUE(fills.empty());
}

TEST_F(OrderBookTest, MarketOrderWithGtcStillNeverRests) {
  EXPECT_EQ(market(1_oid, Side::Sell, 8_qty, TimeInForce::GTC).status,
            OrderStatus::Cancelled);
  EXPECT_EQ(book.order_count(), 0u);
}

// ---- IOC / FOK ------------------------------------------------------------

TEST_F(OrderBookTest, IocFillsWhatItCanAndCancelsRest) {
  limit(1_oid, Side::Sell, 100_px, 5_qty);
  limit(2_oid, Side::Sell, 102_px, 5_qty);
  EXPECT_EQ(limit(3_oid, Side::Buy, 101_px, 10_qty, TimeInForce::IOC),
            (AddResult{OrderStatus::Cancelled, RejectReason::None, 5_qty, 0_qty}));
  EXPECT_EQ(fills.size(), 1u);
  EXPECT_FALSE(book.best_bid().has_value());
  EXPECT_EQ(book.best_ask(), 102_px);
}

TEST_F(OrderBookTest, IocFullyFilledReportsFilled) {
  limit(1_oid, Side::Sell, 100_px, 5_qty);
  EXPECT_EQ(limit(2_oid, Side::Buy, 100_px, 5_qty, TimeInForce::IOC).status,
            OrderStatus::Filled);
}

TEST_F(OrderBookTest, FokFillsWhenEnoughQuantityAcrossLevels) {
  limit(1_oid, Side::Sell, 100_px, 5_qty);
  limit(2_oid, Side::Sell, 101_px, 5_qty);
  EXPECT_EQ(limit(3_oid, Side::Buy, 101_px, 10_qty, TimeInForce::FOK),
            (AddResult{OrderStatus::Filled, RejectReason::None, 10_qty, 0_qty}));
  EXPECT_EQ(fills.size(), 2u);
}

TEST_F(OrderBookTest, FokKilledLeavesBookUntouched) {
  limit(1_oid, Side::Sell, 100_px, 5_qty);
  limit(2_oid, Side::Sell, 102_px, 5_qty);  // beyond the FOK limit
  EXPECT_EQ(limit(3_oid, Side::Buy, 101_px, 6_qty, TimeInForce::FOK),
            (AddResult{OrderStatus::Cancelled, RejectReason::None, 0_qty, 0_qty}));
  EXPECT_TRUE(fills.empty());
  EXPECT_EQ(book.volume_at(Side::Sell, 100_px), 5_qty);
  EXPECT_EQ(book.order_count(), 2u);
}

TEST_F(OrderBookTest, MarketFokKilledWhenBookTooThin) {
  limit(1_oid, Side::Buy, 100_px, 5_qty);
  EXPECT_EQ(market(2_oid, Side::Sell, 6_qty, TimeInForce::FOK).status,
            OrderStatus::Cancelled);
  EXPECT_TRUE(fills.empty());
  EXPECT_EQ(book.volume_at(Side::Buy, 100_px), 5_qty);
}

// ---- cancel ---------------------------------------------------------------

TEST_F(OrderBookTest, CancelRemovesOrderAndEmptyLevel) {
  limit(1_oid, Side::Buy, 100_px, 10_qty);
  EXPECT_TRUE(book.cancel(1_oid));
  EXPECT_EQ(book.order_count(), 0u);
  EXPECT_EQ(book.level_count(Side::Buy), 0u);
  EXPECT_FALSE(book.best_bid().has_value());
  EXPECT_FALSE(book.cancel(1_oid));
}

TEST_F(OrderBookTest, CancelUnknownIdReturnsFalse) {
  EXPECT_FALSE(book.cancel(42_oid));
}

TEST_F(OrderBookTest, CancelMiddleOrderPreservesQueueOfOthers) {
  limit(1_oid, Side::Sell, 100_px, 5_qty);
  limit(2_oid, Side::Sell, 100_px, 5_qty);
  limit(3_oid, Side::Sell, 100_px, 5_qty);
  EXPECT_TRUE(book.cancel(2_oid));
  EXPECT_EQ(book.volume_at(Side::Sell, 100_px), 10_qty);
  limit(4_oid, Side::Buy, 100_px, 10_qty);
  ASSERT_EQ(fills.size(), 2u);
  EXPECT_EQ(fills[0].resting_id, 1_oid);
  EXPECT_EQ(fills[1].resting_id, 3_oid);
}

TEST_F(OrderBookTest, CancelPartiallyFilledOrder) {
  limit(1_oid, Side::Sell, 100_px, 10_qty);
  limit(2_oid, Side::Buy, 100_px, 4_qty);
  EXPECT_TRUE(book.cancel(1_oid));
  EXPECT_EQ(book.volume_at(Side::Sell, 100_px), 0_qty);
  EXPECT_EQ(book.order_count(), 0u);
}

TEST_F(OrderBookTest, FilledOrderCannotBeCancelled) {
  limit(1_oid, Side::Sell, 100_px, 5_qty);
  limit(2_oid, Side::Buy, 100_px, 5_qty);
  EXPECT_FALSE(book.cancel(1_oid));
  EXPECT_FALSE(book.cancel(2_oid));
}

// ---- validation -----------------------------------------------------------

TEST_F(OrderBookTest, RejectsNonPositiveQuantity) {
  EXPECT_EQ(limit(1_oid, Side::Buy, 100_px, 0_qty),
            (AddResult{OrderStatus::Rejected, RejectReason::InvalidQuantity}));
  EXPECT_EQ(limit(2_oid, Side::Buy, 100_px, -5_qty).reason,
            RejectReason::InvalidQuantity);
  EXPECT_EQ(book.order_count(), 0u);
}

TEST_F(OrderBookTest, RejectsNonPositiveLimitPrice) {
  EXPECT_EQ(limit(1_oid, Side::Buy, 0_px, 5_qty).reason,
            RejectReason::InvalidPrice);
  EXPECT_EQ(limit(2_oid, Side::Sell, -1_px, 5_qty).reason,
            RejectReason::InvalidPrice);
}

TEST_F(OrderBookTest, RejectsDuplicateRestingId) {
  limit(1_oid, Side::Buy, 100_px, 5_qty);
  EXPECT_EQ(limit(1_oid, Side::Sell, 200_px, 5_qty).reason,
            RejectReason::DuplicateOrderId);
  EXPECT_EQ(book.order_count(), 1u);
}

TEST_F(OrderBookTest, RejectsWrongSymbol) {
  EXPECT_EQ(book.add({1_oid, kAcct, 2_sym, Side::Buy, OrderType::Limit,
                      TimeInForce::GTC, 100_px, 5_qty},
                     fills)
                .reason,
            RejectReason::WrongSymbol);
}

TEST_F(OrderBookTest, BookIsNeverCrossedAfterMatching) {
  limit(1_oid, Side::Sell, 101_px, 5_qty);
  limit(2_oid, Side::Sell, 103_px, 5_qty);
  limit(3_oid, Side::Buy, 99_px, 5_qty);
  limit(4_oid, Side::Buy, 104_px, 7_qty);  // 5 @ 101, 2 @ 103 -> filled
  EXPECT_EQ(book.best_bid(), 99_px);
  EXPECT_EQ(book.best_ask(), 103_px);
  limit(5_oid, Side::Sell, 98_px, 20_qty);  // 5 @ 99, rests 15 @ 98
  EXPECT_FALSE(book.best_bid().has_value());
  EXPECT_EQ(book.best_ask(), 98_px);
  limit(6_oid, Side::Buy, 100_px, 4_qty);  // 4 @ 98
  EXPECT_EQ(book.volume_at(Side::Sell, 98_px), 11_qty);
  ASSERT_TRUE(book.best_ask().has_value());
  if (book.best_bid()) {
    EXPECT_LT(*book.best_bid(), *book.best_ask());
  }
}

}  // namespace
}  // namespace ome
