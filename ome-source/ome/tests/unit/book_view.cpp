#include <gtest/gtest.h>

#include "ome/order_book.hpp"

namespace ome {
TEST(OrderBook, BoundSymbolsShareTheLiveIndex) {
  RecordingSink sink;
  MatchingEngine engine(sink, 8);
  OrderBook first(1, engine), second(2, engine);
  NewOrder buy{42, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 1000, 5};
  first.process(buy);
  EXPECT_EQ(first.find(42), buy);
  EXPECT_FALSE(second.find(42));
  EXPECT_THROW(second.process(buy), std::invalid_argument);
  buy.symbol = 2;
  second.process(buy);
  EXPECT_EQ(sink.events.back(), Event(Rejected{42, 2, Reason::Duplicate}));
}
}  // namespace ome
