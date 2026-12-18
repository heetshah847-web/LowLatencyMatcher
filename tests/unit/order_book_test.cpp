#include "ome/order_book.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace ome {
namespace {

constexpr SymbolId kSym = 1;

class OrderBookTest : public ::testing::Test {
 protected:
  AddResult limit(OrderId id, Side side, Price price, Quantity qty,
                  TimeInForce tif = TimeInForce::GTC) {
    return book.add({id, kSym, side, OrderType::Limit, tif, price, qty}, trades);
  }
  AddResult market(OrderId id, Side side, Quantity qty,
                   TimeInForce tif = TimeInForce::IOC) {
    return book.add({id, kSym, side, OrderType::Market, tif, 0, qty}, trades);
  }

  OrderBook book{kSym};
  std::vector<Trade> trades;
};

// ---- resting and best prices ----------------------------------------------

TEST_F(OrderBookTest, EmptyBookHasNoBestPrices) {
  EXPECT_FALSE(book.best_bid().has_value());
  EXPECT_FALSE(book.best_ask().has_value());
  EXPECT_EQ(book.order_count(), 0u);
}

TEST_F(OrderBookTest, NonCrossingLimitOrdersRest) {
  EXPECT_EQ(limit(1, Side::Buy, 99, 10),
            (AddResult{OrderStatus::Rested, RejectReason::None, 0, 10}));
  EXPECT_EQ(limit(2, Side::Sell, 101, 5).status, OrderStatus::Rested);
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(book.best_bid(), 99);
  EXPECT_EQ(book.best_ask(), 101);
  EXPECT_EQ(book.order_count(), 2u);
}

TEST_F(OrderBookTest, BestBidIsHighestAndBestAskIsLowest) {
  limit(1, Side::Buy, 97, 1);
  limit(2, Side::Buy, 99, 1);
  limit(3, Side::Buy, 98, 1);
  limit(4, Side::Sell, 103, 1);
  limit(5, Side::Sell, 101, 1);
  limit(6, Side::Sell, 102, 1);
  EXPECT_EQ(book.best_bid(), 99);
  EXPECT_EQ(book.best_ask(), 101);
  EXPECT_EQ(book.level_count(Side::Buy), 3u);
  EXPECT_EQ(book.level_count(Side::Sell), 3u);
}

TEST_F(OrderBookTest, SamePriceOrdersAggregateIntoOneLevel) {
  limit(1, Side::Buy, 100, 10);
  limit(2, Side::Buy, 100, 15);
  EXPECT_EQ(book.level_count(Side::Buy), 1u);
  EXPECT_EQ(book.volume_at(Side::Buy, 100), 25);
  EXPECT_EQ(book.volume_at(Side::Buy, 99), 0);
}

TEST_F(OrderBookTest, RestingOrdersGetIncreasingSequence) {
  limit(1, Side::Buy, 100, 1);
  limit(2, Side::Sell, 105, 1);
  ASSERT_NE(book.find(1), nullptr);
  ASSERT_NE(book.find(2), nullptr);
  EXPECT_LT(book.find(1)->seq, book.find(2)->seq);
}

// ---- matching -------------------------------------------------------------

TEST_F(OrderBookTest, CrossingLimitFillsFullyAtRestingPrice) {
  limit(1, Side::Sell, 100, 10);
  EXPECT_EQ(limit(2, Side::Buy, 105, 10),
            (AddResult{OrderStatus::Filled, RejectReason::None, 10, 0}));
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0], (Trade{kSym, 2, 1, Side::Buy, 100, 10}));
  EXPECT_EQ(book.order_count(), 0u);
  EXPECT_FALSE(book.best_ask().has_value());
}

TEST_F(OrderBookTest, SellAggressorTradesAtRestingBidPrice) {
  limit(1, Side::Buy, 100, 10);
  limit(2, Side::Sell, 95, 10);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0], (Trade{kSym, 2, 1, Side::Sell, 100, 10}));
}

TEST_F(OrderBookTest, PartialFillOfIncomingRestsRemainder) {
  limit(1, Side::Sell, 100, 4);
  EXPECT_EQ(limit(2, Side::Buy, 100, 10),
            (AddResult{OrderStatus::Rested, RejectReason::None, 4, 6}));
  EXPECT_EQ(book.best_bid(), 100);
  EXPECT_EQ(book.volume_at(Side::Buy, 100), 6);
  EXPECT_FALSE(book.best_ask().has_value());
  ASSERT_NE(book.find(2), nullptr);
  EXPECT_EQ(book.find(2)->qty, 10);
  EXPECT_EQ(book.find(2)->remaining, 6);
}

TEST_F(OrderBookTest, PartialFillOfRestingOrderKeepsItAtFront) {
  limit(1, Side::Sell, 100, 10);
  limit(2, Side::Sell, 100, 10);
  limit(3, Side::Buy, 100, 3);
  limit(4, Side::Buy, 100, 3);
  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[0].resting_id, 1u);
  EXPECT_EQ(trades[1].resting_id, 1u);
  EXPECT_EQ(book.find(1)->remaining, 4);
  EXPECT_EQ(book.volume_at(Side::Sell, 100), 14);
}

TEST_F(OrderBookTest, TimePriorityWithinLevel) {
  limit(1, Side::Sell, 100, 5);
  limit(2, Side::Sell, 100, 5);
  limit(3, Side::Sell, 100, 5);
  limit(4, Side::Buy, 100, 12);
  ASSERT_EQ(trades.size(), 3u);
  EXPECT_EQ(trades[0], (Trade{kSym, 4, 1, Side::Buy, 100, 5}));
  EXPECT_EQ(trades[1], (Trade{kSym, 4, 2, Side::Buy, 100, 5}));
  EXPECT_EQ(trades[2], (Trade{kSym, 4, 3, Side::Buy, 100, 2}));
  EXPECT_EQ(book.find(3)->remaining, 3);
}

TEST_F(OrderBookTest, PricePriorityBeatsTimePriority) {
  limit(1, Side::Sell, 102, 5);  // earlier but worse price
  limit(2, Side::Sell, 101, 5);
  limit(3, Side::Buy, 102, 5);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].resting_id, 2u);
  EXPECT_EQ(trades[0].price, 101);
}

TEST_F(OrderBookTest, AggressiveLimitSweepsLevelsUpToItsPrice) {
  limit(1, Side::Sell, 100, 5);
  limit(2, Side::Sell, 101, 5);
  limit(3, Side::Sell, 102, 5);
  limit(4, Side::Sell, 103, 5);
  EXPECT_EQ(limit(5, Side::Buy, 102, 20),
            (AddResult{OrderStatus::Rested, RejectReason::None, 15, 5}));
  ASSERT_EQ(trades.size(), 3u);
  EXPECT_EQ(trades[0].price, 100);
  EXPECT_EQ(trades[1].price, 101);
  EXPECT_EQ(trades[2].price, 102);
  EXPECT_EQ(book.best_bid(), 102);
  EXPECT_EQ(book.best_ask(), 103);
}

TEST_F(OrderBookTest, NoTradeWhenPricesDoNotCross) {
  limit(1, Side::Sell, 101, 5);
  limit(2, Side::Buy, 100, 5);
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(book.order_count(), 2u);
}

TEST_F(OrderBookTest, TradesAreAppendedNotCleared) {
  limit(1, Side::Sell, 100, 5);
  trades.push_back({kSym, 99, 98, Side::Buy, 1, 1});
  limit(2, Side::Buy, 100, 5);
  EXPECT_EQ(trades.size(), 2u);
}

// ---- market orders --------------------------------------------------------

TEST_F(OrderBookTest, MarketOrderSweepsAllLevels) {
  limit(1, Side::Buy, 100, 5);
  limit(2, Side::Buy, 99, 5);
  limit(3, Side::Buy, 90, 5);
  EXPECT_EQ(market(4, Side::Sell, 15),
            (AddResult{OrderStatus::Filled, RejectReason::None, 15, 0}));
  ASSERT_EQ(trades.size(), 3u);
  EXPECT_EQ(trades[2].price, 90);
  EXPECT_EQ(book.order_count(), 0u);
}

TEST_F(OrderBookTest, MarketOrderRemainderIsCancelledNotRested) {
  limit(1, Side::Sell, 100, 5);
  EXPECT_EQ(market(2, Side::Buy, 8),
            (AddResult{OrderStatus::Cancelled, RejectReason::None, 5, 0}));
  EXPECT_EQ(book.order_count(), 0u);
  EXPECT_FALSE(book.best_bid().has_value());
}

TEST_F(OrderBookTest, MarketOrderIntoEmptyBookIsCancelled) {
  EXPECT_EQ(market(1, Side::Buy, 8).status, OrderStatus::Cancelled);
  EXPECT_TRUE(trades.empty());
}

TEST_F(OrderBookTest, MarketOrderWithGtcStillNeverRests) {
  EXPECT_EQ(market(1, Side::Sell, 8, TimeInForce::GTC).status,
            OrderStatus::Cancelled);
  EXPECT_EQ(book.order_count(), 0u);
}

// ---- IOC / FOK ------------------------------------------------------------

TEST_F(OrderBookTest, IocFillsWhatItCanAndCancelsRest) {
  limit(1, Side::Sell, 100, 5);
  limit(2, Side::Sell, 102, 5);
  EXPECT_EQ(limit(3, Side::Buy, 101, 10, TimeInForce::IOC),
            (AddResult{OrderStatus::Cancelled, RejectReason::None, 5, 0}));
  EXPECT_EQ(trades.size(), 1u);
  EXPECT_FALSE(book.best_bid().has_value());
  EXPECT_EQ(book.best_ask(), 102);
}

TEST_F(OrderBookTest, IocFullyFilledReportsFilled) {
  limit(1, Side::Sell, 100, 5);
  EXPECT_EQ(limit(2, Side::Buy, 100, 5, TimeInForce::IOC).status,
            OrderStatus::Filled);
}

TEST_F(OrderBookTest, FokFillsWhenEnoughQuantityAcrossLevels) {
  limit(1, Side::Sell, 100, 5);
  limit(2, Side::Sell, 101, 5);
  EXPECT_EQ(limit(3, Side::Buy, 101, 10, TimeInForce::FOK),
            (AddResult{OrderStatus::Filled, RejectReason::None, 10, 0}));
  EXPECT_EQ(trades.size(), 2u);
}

TEST_F(OrderBookTest, FokKilledLeavesBookUntouched) {
  limit(1, Side::Sell, 100, 5);
  limit(2, Side::Sell, 102, 5);  // beyond the FOK limit, must not count
  EXPECT_EQ(limit(3, Side::Buy, 101, 6, TimeInForce::FOK),
            (AddResult{OrderStatus::Cancelled, RejectReason::None, 0, 0}));
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(book.volume_at(Side::Sell, 100), 5);
  EXPECT_EQ(book.order_count(), 2u);
}

TEST_F(OrderBookTest, MarketFokKilledWhenBookTooThin) {
  limit(1, Side::Buy, 100, 5);
  EXPECT_EQ(market(2, Side::Sell, 6, TimeInForce::FOK).status,
            OrderStatus::Cancelled);
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(book.volume_at(Side::Buy, 100), 5);
}

// ---- cancel ---------------------------------------------------------------

TEST_F(OrderBookTest, CancelRemovesOrderAndEmptyLevel) {
  limit(1, Side::Buy, 100, 10);
  EXPECT_TRUE(book.cancel(1));
  EXPECT_EQ(book.order_count(), 0u);
  EXPECT_EQ(book.level_count(Side::Buy), 0u);
  EXPECT_FALSE(book.best_bid().has_value());
  EXPECT_FALSE(book.cancel(1));
}

TEST_F(OrderBookTest, CancelUnknownIdReturnsFalse) {
  EXPECT_FALSE(book.cancel(42));
}

TEST_F(OrderBookTest, CancelMiddleOrderPreservesQueueOfOthers) {
  limit(1, Side::Sell, 100, 5);
  limit(2, Side::Sell, 100, 5);
  limit(3, Side::Sell, 100, 5);
  EXPECT_TRUE(book.cancel(2));
  EXPECT_EQ(book.volume_at(Side::Sell, 100), 10);
  limit(4, Side::Buy, 100, 10);
  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[0].resting_id, 1u);
  EXPECT_EQ(trades[1].resting_id, 3u);
}

TEST_F(OrderBookTest, CancelPartiallyFilledOrder) {
  limit(1, Side::Sell, 100, 10);
  limit(2, Side::Buy, 100, 4);
  EXPECT_TRUE(book.cancel(1));
  EXPECT_EQ(book.volume_at(Side::Sell, 100), 0);
  EXPECT_EQ(book.order_count(), 0u);
}

TEST_F(OrderBookTest, FilledOrderCannotBeCancelled) {
  limit(1, Side::Sell, 100, 5);
  limit(2, Side::Buy, 100, 5);
  EXPECT_FALSE(book.cancel(1));
  EXPECT_FALSE(book.cancel(2));
}

// ---- validation -----------------------------------------------------------

TEST_F(OrderBookTest, RejectsNonPositiveQuantity) {
  EXPECT_EQ(limit(1, Side::Buy, 100, 0),
            (AddResult{OrderStatus::Rejected, RejectReason::InvalidQuantity}));
  EXPECT_EQ(limit(2, Side::Buy, 100, -5).reason, RejectReason::InvalidQuantity);
  EXPECT_EQ(book.order_count(), 0u);
}

TEST_F(OrderBookTest, RejectsNonPositiveLimitPrice) {
  EXPECT_EQ(limit(1, Side::Buy, 0, 5).reason, RejectReason::InvalidPrice);
  EXPECT_EQ(limit(2, Side::Sell, -1, 5).reason, RejectReason::InvalidPrice);
}

TEST_F(OrderBookTest, RejectsDuplicateRestingId) {
  limit(1, Side::Buy, 100, 5);
  EXPECT_EQ(limit(1, Side::Sell, 200, 5).reason, RejectReason::DuplicateOrderId);
  EXPECT_EQ(book.order_count(), 1u);
}

TEST_F(OrderBookTest, RejectsWrongSymbol) {
  EXPECT_EQ(book.add({1, kSym + 1, Side::Buy, OrderType::Limit,
                      TimeInForce::GTC, 100, 5},
                     trades)
                .reason,
            RejectReason::WrongSymbol);
}

TEST_F(OrderBookTest, BookIsNeverCrossedAfterMatching) {
  limit(1, Side::Sell, 101, 5);
  limit(2, Side::Sell, 103, 5);
  limit(3, Side::Buy, 99, 5);
  limit(4, Side::Buy, 104, 7);  // 5 @ 101, 2 @ 103 -> filled
  EXPECT_EQ(book.best_bid(), 99);
  EXPECT_EQ(book.best_ask(), 103);
  limit(5, Side::Sell, 98, 20);  // 5 @ 99, rests 15 @ 98
  EXPECT_FALSE(book.best_bid().has_value());
  EXPECT_EQ(book.best_ask(), 98);
  limit(6, Side::Buy, 100, 4);  // 4 @ 98
  EXPECT_EQ(book.volume_at(Side::Sell, 98), 11);
  ASSERT_TRUE(book.best_ask().has_value());
  if (book.best_bid()) {
    EXPECT_LT(*book.best_bid(), *book.best_ask());
  }
}

}  // namespace
}  // namespace ome
