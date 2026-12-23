#include <gtest/gtest.h>

#include <climits>
#include <map>
#include <random>
#include <unordered_map>
#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/risk/risk_book.hpp"

namespace ome {
namespace {
NewOrder limit(OrderId id, Account account, Side side, Price price, Quantity qty,
               Symbol symbol = 1) {
  return {id, symbol, side, OrderType::Limit, TimeInForce::GTC, price, qty, account};
}
NewOrder market(OrderId id, Account account, Side side, Quantity qty) {
  return {id, 1, side, OrderType::Market, TimeInForce::IOC, 0, qty, account};
}

// The gateway's sequence for one request: check, then either reject or run
// the engine and settle its events.
class RiskTest : public testing::Test {
 protected:
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine{sink, 1024};
  risk::RiskBook risk;
  void send(const Request& request) {
    sink.events.clear();
    risk::Hold hold;
    if (auto why = risk.check(request, hold)) {
      std::visit(
          [&](const auto& r) {
            if constexpr (requires { r.id; }) sink.on(Rejected{r.id, r.symbol, *why});
          },
          request);
    } else {
      engine.process(request);
      risk.settle(request, hold, sink.events);
    }
    ASSERT_TRUE(risk.valid());
  }
  bool rejected_for_risk() const {
    return sink.events.size() == 1 && std::holds_alternative<Rejected>(sink.events[0]) &&
           std::get<Rejected>(sink.events[0]).reason == Reason::Risk;
  }
  bool accepted() const {
    return !sink.events.empty() && (std::holds_alternative<Accepted>(sink.events[0]) ||
                                    std::holds_alternative<Modified>(sink.events[0]));
  }
};

TEST_F(RiskTest, OrderSizeAndNotionalAreInclusiveLimits) {
  risk.set_limits(RiskLimits{.max_order_qty = 100, .max_order_notional = 5000});
  send(limit(1, 7, Side::Buy, 50, 100));
  EXPECT_TRUE(accepted());
  send(limit(2, 7, Side::Buy, 10, 101));
  EXPECT_TRUE(rejected_for_risk());
  send(limit(3, 7, Side::Buy, 51, 100));
  EXPECT_TRUE(rejected_for_risk());
  EXPECT_EQ(engine.size(), 1u);
}

TEST_F(RiskTest, OpenNotionalIsReservedAndReleasedOnCancelAndFill) {
  risk.set_limits(7, RiskLimits{.max_open_notional = 1000});
  send(limit(1, 7, Side::Buy, 50, 10));
  send(limit(2, 7, Side::Buy, 50, 10));
  EXPECT_EQ(risk.open_notional(7), 1000u);
  send(limit(3, 7, Side::Buy, 1, 1));
  EXPECT_TRUE(rejected_for_risk());
  send(CancelOrder{2, 1, 7});
  EXPECT_EQ(risk.open_notional(7), 500u);
  // Account 8 has no limits. Its sell fills 4 of order 1 at 50.
  send(limit(4, 8, Side::Sell, 50, 4));
  EXPECT_EQ(risk.open_notional(7), 300u);
  EXPECT_EQ(risk.open_notional(8), 0u);
  EXPECT_EQ(risk.position(7, 1), 4);
  EXPECT_EQ(risk.position(8, 1), -4);
  send(limit(5, 7, Side::Buy, 70, 10));
  EXPECT_TRUE(accepted());
  EXPECT_EQ(risk.open_notional(7), 1000u);
}

// A market order reserves at kMaxPrice and releases at that price whatever it
// trades at, so the reservation always returns to zero.
TEST_F(RiskTest, MarketOrdersReserveTheWorstPrice) {
  risk.set_limits(7, RiskLimits{.max_open_notional = 5 * kMaxPrice});
  send(market(1, 7, Side::Buy, 6));
  EXPECT_TRUE(rejected_for_risk());
  send(limit(2, 8, Side::Sell, 100, 3));
  send(market(3, 7, Side::Buy, 5));
  EXPECT_TRUE(accepted());
  EXPECT_EQ(risk.open_notional(7), 0u);
  EXPECT_EQ(risk.position(7, 1), 3);
}

TEST_F(RiskTest, PositionLimitCountsEveryOpenOrderOnTheSide) {
  risk.set_limits(7, RiskLimits{.max_position = 10});
  send(limit(1, 7, Side::Buy, 100, 6));
  send(limit(2, 7, Side::Buy, 99, 4));
  send(limit(3, 7, Side::Buy, 98, 1));
  EXPECT_TRUE(rejected_for_risk());
  // Other symbols have their own position.
  send(limit(4, 7, Side::Buy, 98, 10, 2));
  EXPECT_TRUE(accepted());
  send(limit(5, 7, Side::Sell, 200, 11));
  EXPECT_TRUE(rejected_for_risk());
  send(limit(6, 7, Side::Sell, 200, 10));
  EXPECT_TRUE(accepted());
  // Filling order 1 makes the account long 6 with 4 still bid, so no buy
  // fits, and selling 16 at most would end at -10.
  send(limit(7, 8, Side::Sell, 100, 6));
  EXPECT_EQ(risk.position(7, 1), 6);
  send(CancelOrder{6, 1, 7});
  send(limit(8, 7, Side::Buy, 90, 1));
  EXPECT_TRUE(rejected_for_risk());
  send(limit(9, 7, Side::Sell, 300, 16));
  EXPECT_TRUE(accepted());
  send(limit(10, 7, Side::Sell, 300, 1));
  EXPECT_TRUE(rejected_for_risk());
}

TEST_F(RiskTest, RejectedModificationLeavesTheOrderIntact) {
  risk.set_limits(7, RiskLimits{.max_open_notional = 1000});
  send(limit(1, 7, Side::Buy, 50, 10));
  send(limit(2, 9, Side::Buy, 50, 10));
  send(ModifyOrder{1, 1, 150, 10, 7});
  EXPECT_TRUE(rejected_for_risk());
  send(ModifyOrder{1, 1, 50, 30, 7});
  EXPECT_TRUE(rejected_for_risk());
  EXPECT_EQ(engine.find(1)->qty, 10u);
  EXPECT_EQ(engine.find(1)->price, 50);
  EXPECT_EQ(risk.open_notional(7), 500u);
  // Still first in the queue: a seller fills order 1 before order 2.
  send(limit(3, 8, Side::Sell, 50, 1));
  EXPECT_EQ(sink.events.at(1), Event(Fill{1, 3, 1, 50, 1}));
  // Reductions and moves that stay within the limit pass.
  send(ModifyOrder{1, 1, 100, 9, 7});
  EXPECT_TRUE(accepted());
  EXPECT_EQ(risk.open_notional(7), 900u);
}

// Two requests checked before either reaches a shard, like a batch split
// over two shards: the first one's reservation already counts.
TEST_F(RiskTest, ReservationsCountBeforeTheEngineAnswers) {
  risk.set_limits(7, RiskLimits{.max_open_notional = 1000});
  const Request a = limit(1, 7, Side::Buy, 100, 6, 1), b = limit(2, 7, Side::Buy, 100, 6, 2),
                c = limit(3, 7, Side::Buy, 100, 4, 2);
  risk::Hold ha, hb, hc;
  EXPECT_FALSE(risk.check(a, ha));
  EXPECT_EQ(risk.check(b, hb), Reason::Risk);
  EXPECT_FALSE(risk.check(c, hc));
  for (auto [request, hold] : {std::pair{a, ha}, std::pair{c, hc}}) {
    sink.events.clear();
    engine.process(request);
    risk.settle(request, hold, sink.events);
  }
  EXPECT_EQ(risk.open_notional(7), 1000u);
  EXPECT_TRUE(risk.valid());
}

// A modification checked in the same batch as a fill that removes its order:
// the hold must still be released though the order is gone.
TEST_F(RiskTest, HoldIsReleasedWhenTheOrderFilledFirst) {
  send(limit(1, 7, Side::Buy, 50, 10));
  const Request grow = ModifyOrder{1, 1, 60, 20, 7};
  risk::Hold hold;
  ASSERT_FALSE(risk.check(grow, hold));
  EXPECT_EQ(risk.open_notional(7), 1200u);
  // The fill, settled while the modification is still held.
  const Request sell = limit(2, 8, Side::Sell, 50, 10);
  risk::Hold other;
  ASSERT_FALSE(risk.check(sell, other));
  sink.events.clear();
  engine.process(sell);
  risk.settle(sell, other, sink.events);
  sink.events.clear();
  engine.process(grow);
  EXPECT_EQ(sink.events, (std::vector<Event>{Rejected{1, 1, Reason::Unknown}}));
  risk.settle(grow, hold, sink.events);
  EXPECT_EQ(risk.open_notional(7), 0u);
  EXPECT_EQ(risk.open_qty(7, 1, Side::Buy), 0u);
  EXPECT_EQ(risk.position(7, 1), 10);
  EXPECT_TRUE(risk.valid());
}

TEST_F(RiskTest, InvalidAndForeignRequestsPassToTheEngineUnreserved) {
  risk.set_limits(RiskLimits{.max_order_qty = 1});
  send(limit(1, 7, Side::Buy, 0, 5));
  EXPECT_EQ(sink.events, (std::vector<Event>{Rejected{1, 1, Reason::Invalid}}));
  send(limit(2, 7, Side::Buy, 10, 1));
  send(ModifyOrder{2, 1, 10, 5, 8});
  EXPECT_EQ(sink.events, (std::vector<Event>{Rejected{2, 1, Reason::Unauthorized}}));
  send(limit(2, 7, Side::Buy, 10, 1));
  EXPECT_EQ(sink.events, (std::vector<Event>{Rejected{2, 1, Reason::Duplicate}}));
  EXPECT_EQ(risk.open_notional(7), 10u);
  EXPECT_EQ(risk.size(), 1u);
}

// Every sum is checked: with no limits at all, the order that would wrap the
// open notional is still refused, and position arithmetic never wraps.
TEST_F(RiskTest, OverflowFailsSafely) {
  risk::RiskBook book;
  const auto biggest = static_cast<std::uint64_t>(kMaxPrice) * UINT32_MAX;
  const auto fit = UINT64_MAX / biggest;
  risk::Hold hold;
  for (OrderId id = 1; id <= fit; ++id)
    book.admit(NewOrder{id, 1 + static_cast<Symbol>(id % kMaxSymbol), Side::Buy,
                        OrderType::Market, TimeInForce::IOC, 0, UINT32_MAX, 7},
               hold);
  EXPECT_EQ(book.open_notional(7), fit * biggest);
  const NewOrder one_more{fit + 1, 1, Side::Sell, OrderType::Market, TimeInForce::IOC, 0,
                          UINT32_MAX, 7};
  EXPECT_EQ(book.check(one_more, hold), Reason::Risk);
  EXPECT_TRUE(book.valid());

  // INT64_MAX long plus one more unit is within an unlimited position limit,
  // but not within a limit of INT64_MAX: 64-bit signed math would wrap.
  risk::RiskBook positions;
  positions.restore(Position{7, 1, INT64_MAX});
  const auto buy = limit(1, 7, Side::Buy, 10, 1);
  EXPECT_FALSE(positions.check(buy, hold));
  positions.set_limits(RiskLimits{.max_position = INT64_MAX});
  EXPECT_EQ(positions.check(limit(2, 7, Side::Buy, 10, 1), hold), Reason::Risk);
  positions.restore(Position{7, 1, INT64_MIN + 1});
  EXPECT_EQ(positions.check(limit(3, 7, Side::Sell, 10, 1), hold), Reason::Risk);
}
}  // namespace
}  // namespace ome

namespace ome {
namespace {
// Random batches of requests from four accounts, two of them limited, on two
// symbols that also go through call phases. After each batch the risk book
// must reconcile with the engine: reserved notional and open units equal the
// resting orders, positions equal the fills, and no limit is exceeded.
TEST(RiskReconcile, RandomBatchesMatchTheBookAndTheFills) {
  std::mt19937_64 rng(1616);
  auto pick = [&](std::uint64_t n) { return rng() % n; };
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine(sink, 256);
  risk::RiskBook risk;
  const RiskLimits tight{.max_order_qty = 40,
                         .max_order_notional = 3000,
                         .max_open_notional = 6000,
                         .max_position = 60};
  risk.set_limits(1, tight);
  risk.set_limits(2, RiskLimits{.max_open_notional = 2500, .max_position = 25});
  std::unordered_map<OrderId, std::pair<Account, Side>> owner;
  std::map<std::pair<Account, Symbol>, std::int64_t> position;
  std::uint64_t accepted = 0, refused = 0;
  for (int batch = 0; batch < 6000; ++batch) {
    std::vector<std::pair<Request, risk::Hold>> jobs;
    for (auto n = 1 + pick(4); n > 0; --n) {
      const OrderId id = 1 + pick(60);
      const Symbol symbol = 1 + static_cast<Symbol>(pick(2));
      const auto account = static_cast<Account>(pick(4));
      const Price price = 45 + static_cast<Price>(pick(10));
      const auto qty = static_cast<Quantity>(1 + pick(50));
      Request request;
      switch (pick(10)) {
        case 0:
        case 1:
          request = CancelOrder{id, symbol, account};
          break;
        case 2:
        case 3:
          if (auto o = engine.find(id)) {
            request = ModifyOrder{id, o->symbol, price, qty, o->account};
            break;
          }
          [[fallthrough]];
        case 4:
          request = SetPhase{symbol, pick(2) ? Phase::Auction : Phase::Continuous, 50};
          break;
        default:
          const bool at_market = pick(6) == 0;
          request = NewOrder{id,
                             symbol,
                             pick(2) ? Side::Buy : Side::Sell,
                             at_market ? OrderType::Market : OrderType::Limit,
                             at_market ? TimeInForce::IOC : TimeInForce::GTC,
                             at_market ? 0 : price,
                             at_market ? 1 + qty / 10 : qty,
                             account};
      }
      risk::Hold hold;
      if (risk.check(request, hold)) {
        ++refused;
        continue;
      }
      jobs.emplace_back(request, hold);
    }
    for (const auto& [request, hold] : jobs) {
      sink.events.clear();
      engine.process(request);
      risk.settle(request, hold, sink.events);
      for (const auto& e : sink.events) {
        if (const auto* a = std::get_if<Accepted>(&e)) {
          const auto& n = std::get<NewOrder>(request);
          owner[a->id] = {n.account, n.side};
          ++accepted;
        } else if (const auto* f = std::get_if<Fill>(&e)) {
          for (auto id : {f->maker, f->taker}) {
            const auto [account, side] = owner.at(id);
            position[{account, f->symbol}] += side == Side::Buy ? f->qty : -std::int64_t{f->qty};
          }
        }
      }
    }
    ASSERT_TRUE(risk.valid()) << "batch " << batch;
    for (Account account = 0; account < 4; ++account) {
      std::uint64_t notional = 0;
      std::array<std::array<std::uint64_t, 2>, 2> open{};
      for (const auto& [o, shown] : engine.snapshot()) {
        if (o.account != account) continue;
        notional += static_cast<std::uint64_t>(o.price) * o.qty;
        open[o.symbol - 1][o.side == Side::Buy ? 0 : 1] += o.qty;
      }
      ASSERT_EQ(risk.open_notional(account), notional) << "batch " << batch;
      ASSERT_LE(notional, risk.limits(account).max_open_notional);
      for (Symbol s = 1; s <= 2; ++s) {
        const auto held = position[{account, s}];
        ASSERT_EQ(risk.position(account, s), held);
        ASSERT_EQ(risk.open_qty(account, s, Side::Buy), open[s - 1][0]);
        ASSERT_EQ(risk.open_qty(account, s, Side::Sell), open[s - 1][1]);
        const auto limit = static_cast<std::int64_t>(
            std::min<std::uint64_t>(risk.limits(account).max_position, INT64_MAX / 2));
        ASSERT_LE(held + static_cast<std::int64_t>(open[s - 1][0]), limit);
        ASSERT_LE(static_cast<std::int64_t>(open[s - 1][1]) - held, limit);
      }
    }
  }
  // Both outcomes must be common for the run to mean anything.
  EXPECT_GT(accepted, 2000u);
  EXPECT_GT(refused, 1000u);
}
}  // namespace
}  // namespace ome
