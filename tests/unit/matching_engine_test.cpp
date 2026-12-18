#include "ome/matching_engine.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace ome {
namespace {

OrderRequest limit(OrderId id, SymbolId sym, Side side, Price price,
                   Quantity qty) {
  return {id, sym, side, OrderType::Limit, TimeInForce::GTC, price, qty};
}

TEST(MatchingEngine, AddSymbolOnlyOnce) {
  MatchingEngine engine;
  EXPECT_TRUE(engine.add_symbol(1));
  EXPECT_FALSE(engine.add_symbol(1));
  ASSERT_NE(engine.book(1), nullptr);
  EXPECT_EQ(engine.book(1)->symbol(), 1u);
  EXPECT_EQ(engine.book(2), nullptr);
}

TEST(MatchingEngine, RejectsUnknownSymbol) {
  MatchingEngine engine;
  std::vector<Trade> trades;
  EXPECT_EQ(engine.add(limit(1, 7, Side::Buy, 100, 5), trades),
            (AddResult{OrderStatus::Rejected, RejectReason::UnknownSymbol}));
  EXPECT_FALSE(engine.cancel(7, 1));
}

TEST(MatchingEngine, BooksAreIndependentPerSymbol) {
  MatchingEngine engine;
  engine.add_symbol(1);
  engine.add_symbol(2);
  std::vector<Trade> trades;
  engine.add(limit(1, 1, Side::Sell, 100, 5), trades);
  // Same price on another symbol must not match symbol 1's ask.
  EXPECT_EQ(engine.add(limit(2, 2, Side::Buy, 100, 5), trades).status,
            OrderStatus::Rested);
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(engine.book(1)->best_ask(), 100);
  EXPECT_EQ(engine.book(2)->best_bid(), 100);
}

TEST(MatchingEngine, RoutesMatchAndCancel) {
  MatchingEngine engine;
  engine.add_symbol(1);
  engine.add_symbol(2);
  std::vector<Trade> trades;
  engine.add(limit(1, 1, Side::Sell, 100, 5), trades);
  engine.add(limit(2, 1, Side::Buy, 100, 3), trades);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].symbol, 1u);
  EXPECT_FALSE(engine.cancel(2, 1));  // wrong symbol
  EXPECT_TRUE(engine.cancel(1, 1));
  EXPECT_EQ(engine.book(1)->order_count(), 0u);
}

}  // namespace
}  // namespace ome
