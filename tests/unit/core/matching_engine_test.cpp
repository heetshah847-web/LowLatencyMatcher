#include "ome/core/matching_engine.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace ome {
namespace {

using namespace ome::literals;

NewOrder limit(OrderId id, SymbolId sym, Side side, Price price,
               Quantity qty) {
  return {id, 1_acct, sym, side, OrderType::Limit, TimeInForce::GTC, price, qty};
}

TEST(MatchingEngine, AddSymbolOnlyOnce) {
  MatchingEngine engine;
  EXPECT_TRUE(engine.add_symbol(1_sym));
  EXPECT_FALSE(engine.add_symbol(1_sym));
  ASSERT_NE(engine.book(1_sym), nullptr);
  EXPECT_EQ(engine.book(1_sym)->symbol(), 1_sym);
  EXPECT_EQ(engine.book(2_sym), nullptr);
}

TEST(MatchingEngine, RejectsUnknownSymbol) {
  MatchingEngine engine;
  std::vector<Fill> fills;
  EXPECT_EQ(engine.add(limit(1_oid, 7_sym, Side::Buy, 100_px, 5_qty), fills),
            (AddResult{OrderStatus::Rejected, RejectReason::UnknownSymbol}));
  EXPECT_FALSE(engine.cancel({1_oid, 7_sym}));
}

TEST(MatchingEngine, BooksAreIndependentPerSymbol) {
  MatchingEngine engine;
  engine.add_symbol(1_sym);
  engine.add_symbol(2_sym);
  std::vector<Fill> fills;
  engine.add(limit(1_oid, 1_sym, Side::Sell, 100_px, 5_qty), fills);
  // Same price on another symbol must not match symbol 1's ask.
  EXPECT_EQ(engine.add(limit(2_oid, 2_sym, Side::Buy, 100_px, 5_qty), fills)
                .status,
            OrderStatus::Rested);
  EXPECT_TRUE(fills.empty());
  EXPECT_EQ(engine.book(1_sym)->best_ask(), 100_px);
  EXPECT_EQ(engine.book(2_sym)->best_bid(), 100_px);
}

TEST(MatchingEngine, RoutesMatchAndCancel) {
  MatchingEngine engine;
  engine.add_symbol(1_sym);
  engine.add_symbol(2_sym);
  std::vector<Fill> fills;
  engine.add(limit(1_oid, 1_sym, Side::Sell, 100_px, 5_qty), fills);
  engine.add(limit(2_oid, 1_sym, Side::Buy, 100_px, 3_qty), fills);
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].symbol, 1_sym);
  EXPECT_FALSE(engine.cancel({1_oid, 2_sym}));  // wrong symbol
  EXPECT_TRUE(engine.cancel({1_oid, 1_sym}));
  EXPECT_EQ(engine.book(1_sym)->order_count(), 0u);
}

}  // namespace
}  // namespace ome
