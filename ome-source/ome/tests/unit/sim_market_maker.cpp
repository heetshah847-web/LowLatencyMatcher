#include <gtest/gtest.h>

#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/sim/market_maker.hpp"

namespace ome::sim {
namespace {

constexpr Account kBot = 99;
constexpr QuoteConfig kConfig{.half_spread = 2, .size = 10, .limit = 30, .skew = 10,
                              .start = 1000};

struct Forward {
  MarketMaker* bot = nullptr;
  std::vector<Event> events;
  template <class T>
  void on(const T& e) {
    events.emplace_back(e);
    bot->on(e);
  }
};

class Maker : public testing::Test {
 protected:
  MarketMaker bot{1, kBot, kConfig, Fees{-1, 3}, 1'000'000};
  Forward sink{&bot, {}};
  MatchingEngine<Forward> engine{sink, 256};
  OrderId next = 1;

  void send(const Request& r) {
    engine.process(r);
    ASSERT_TRUE(engine.valid());
    check_limit();
  }
  void requote() {
    for (const auto& r : bot.requote()) send(r);
    check_bot_matches_engine();
  }
  void check_limit() {
    EXPECT_LE(bot.worst_long(), kConfig.limit);
    EXPECT_GE(bot.worst_short(), -kConfig.limit);
  }
  // The bot's idea of its orders must agree with the engine's book.
  void check_bot_matches_engine() {
    for (const auto side : {Side::Buy, Side::Sell}) {
      const auto& o = bot.order(side);
      if (!o.qty) continue;
      const auto live = engine.find(o.id);
      ASSERT_TRUE(live) << "order " << o.id;
      EXPECT_EQ(live->price, o.price);
      EXPECT_EQ(live->qty, o.qty);
      EXPECT_EQ(live->side, side);
      EXPECT_EQ(live->account, kBot);
    }
  }
  void rest(Side side, Price price, Quantity qty) {
    send(NewOrder{next++, 1, side, OrderType::Limit, TimeInForce::GTC, price, qty, 1});
  }
  void hit(Side side, Quantity qty) {
    send(NewOrder{next++, 1, side, OrderType::Market, TimeInForce::IOC, 0, qty, 2});
  }
};

TEST_F(Maker, QuotesAroundTheStartOnAnEmptyBook) {
  requote();
  EXPECT_EQ(bot.order(Side::Buy), (MarketMaker::Order{1'000'000, 998, 10}));
  EXPECT_EQ(bot.order(Side::Sell), (MarketMaker::Order{1'000'001, 1002, 10}));
  EXPECT_TRUE(bot.requote().empty());  // Nothing changed.
  EXPECT_EQ(bot.counters().news, 2U);
}

TEST_F(Maker, CentresOnTheRestOfTheMarket) {
  rest(Side::Buy, 1100, 5);
  rest(Side::Sell, 1110, 5);
  requote();
  EXPECT_EQ(bot.fair(), money(1105));
  EXPECT_EQ(bot.order(Side::Buy).price, 1103);
  EXPECT_EQ(bot.order(Side::Sell).price, 1107);
  // Its own quotes now form the touch, but fair value ignores them.
  EXPECT_EQ(bot.view().best(Side::Buy), 1103);
  EXPECT_EQ(bot.touch(Side::Buy), 1100);
  EXPECT_TRUE(bot.requote().empty());
  // A seller improves the offer to 1104: fair value drops to 1102 and the bot
  // follows with modifications, keeping its ids.
  rest(Side::Sell, 1104, 5);
  requote();
  EXPECT_EQ(bot.fair(), money(1102));
  EXPECT_EQ(bot.order(Side::Buy), (MarketMaker::Order{1'000'000, 1100, 10}));
  EXPECT_EQ(bot.order(Side::Sell), (MarketMaker::Order{1'000'001, 1104, 10}));
  EXPECT_EQ(bot.counters().modifies, 2U);
}

TEST_F(Maker, MakerFillsUpdateTheLedgerAndSkewTheQuotes) {
  rest(Side::Buy, 990, 50);
  rest(Side::Sell, 1010, 50);
  requote();  // 998 / 1002 around 1000.
  hit(Side::Sell, 4);  // Hits the bot's bid first: it is the best bid.
  const auto& l = bot.ledger();
  EXPECT_EQ(l.position, 4);
  EXPECT_EQ(l.maker_fills, 1U);
  EXPECT_EQ(l.fees, -4);  // Rebate.
  // Mid before the fill was (998 + 1002) / 2 = 1000: two ticks of edge.
  EXPECT_EQ(l.spread, 4 * 2 * kScale);
  EXPECT_EQ(bot.order(Side::Buy).qty, 6U);
  requote();
  // Long 4 at one tick per 10 units: reservation 999.6.
  EXPECT_EQ(bot.order(Side::Buy).price, 997);
  EXPECT_EQ(bot.order(Side::Sell).price, 1002);
  EXPECT_EQ(bot.order(Side::Buy).qty, 10U);
}

TEST_F(Maker, OneSidedSellingStopsAtTheHardLimit) {
  rest(Side::Buy, 900, 1000);
  rest(Side::Sell, 1100, 1000);
  for (int round = 0; round < 20; ++round) {
    requote();
    hit(Side::Sell, 7);  // Every round someone sells into the bot's bid.
  }
  requote();
  const auto& l = bot.ledger();
  EXPECT_EQ(l.position, kConfig.limit);
  EXPECT_EQ(bot.order(Side::Buy).qty, 0U);  // No room left to buy.
  EXPECT_EQ(bot.order(Side::Sell).qty, 10U);
  // Skew pulled the ask down to sell inventory: three ticks below 1000.
  EXPECT_EQ(bot.order(Side::Sell).price, 999);
  // Later sellers reach the background bid instead.
  hit(Side::Sell, 5);
  EXPECT_EQ(l.position, kConfig.limit);
}

TEST_F(Maker, OneSidedBuyingStopsAtTheShortLimit) {
  for (int round = 0; round < 20; ++round) {
    requote();
    hit(Side::Buy, 9);
  }
  requote();
  EXPECT_EQ(bot.ledger().position, -kConfig.limit);
  EXPECT_EQ(bot.order(Side::Sell).qty, 0U);
  EXPECT_EQ(bot.ledger().unmarked, 0U);  // Its own quotes always gave a mid.
  // The quotes chased the price up without ever trading with each other.
  for (const auto& e : sink.events) {
    if (const auto* c = std::get_if<Cancelled>(&e)) {
      EXPECT_NE(c->reason, Reason::SelfTrade);
    }
  }
  EXPECT_GT(bot.order(Side::Buy).price, 1010);
}

TEST_F(Maker, WithdrawLeavesNothingResting) {
  requote();
  for (const auto& r : bot.withdraw()) send(r);
  EXPECT_EQ(engine.size(), 0U);
  EXPECT_EQ(bot.order(Side::Buy).qty, 0U);
  EXPECT_EQ(bot.order(Side::Sell).qty, 0U);
  EXPECT_TRUE(bot.withdraw().empty());
}

TEST(MakerRejects, ARejectedQuoteIsForgotten) {
  MarketMaker bot{1, kBot, kConfig, {}, 500};
  Forward sink{&bot, {}};
  MatchingEngine<Forward> engine{sink, 1};  // Room for one order only.
  for (const auto& r : bot.requote()) engine.process(r);
  EXPECT_EQ(bot.order(Side::Buy).qty, 10U);
  EXPECT_EQ(bot.order(Side::Sell).qty, 0U);
  EXPECT_EQ(bot.counters().rejects, 1U);
  // It tries again on the next requote with a fresh id.
  const auto again = bot.requote();
  ASSERT_EQ(again.size(), 1U);
  EXPECT_EQ(std::get<NewOrder>(again[0]).id, 502U);
}

}  // namespace
}  // namespace ome::sim
