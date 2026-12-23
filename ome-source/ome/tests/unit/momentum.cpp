#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <map>
#include <optional>
#include <vector>

#include "ome/simtime/ledger.hpp"
#include "ome/simtime/momentum.hpp"
#include "ome/simtime/momentum_scenario.hpp"
#include "ome/simtime/order_tracker.hpp"
#include "ome/simtime/price_window.hpp"
#include "ome/simtime/trend_market.hpp"
#include "ome/simtime/rng.hpp"

namespace ome::simtime {
namespace {

TEST(Fees, ChargesRoundUpAndRebatesRoundDown) {
  EXPECT_EQ(FeeSchedule::fee(10'000, 1), 1);
  EXPECT_EQ(FeeSchedule::fee(10'001, 1), 2);   // 1.0001 ticks -> 2.
  EXPECT_EQ(FeeSchedule::fee(1, 1), 1);        // Any charge costs at least a tick.
  EXPECT_EQ(FeeSchedule::fee(0, 5), 0);
  EXPECT_EQ(FeeSchedule::fee(19'999, -1), -1);  // 1.9999 ticks rebate -> 1.
  EXPECT_EQ(FeeSchedule::fee(9'999, -1), 0);
  EXPECT_EQ(FeeSchedule::fee(10'000, 0), 0);
}

TEST(Fees, ExtremeValuesStayInRange) {
  const FeeSchedule max{.maker_bps = -10'000, .taker_bps = 10'000};
  ASSERT_TRUE(max.valid());
  const Quantity q = 0xffffffffU;
  EXPECT_EQ(max.charge(kMaxPrice, q, false), kMaxPrice * static_cast<std::int64_t>(q));
  EXPECT_EQ(max.charge(kMaxPrice, q, true), -kMaxPrice * static_cast<std::int64_t>(q));
  EXPECT_FALSE((FeeSchedule{.maker_bps = 10'001}.valid()));
  EXPECT_FALSE((FeeSchedule{.taker_bps = -10'001}.valid()));
}

TEST(LedgerTest, TracksPositionCashAndRoles) {
  const FeeSchedule fees{.maker_bps = -2, .taker_bps = 5};
  Ledger l;
  l.fill(Side::Buy, 1000, 30, false, fees);  // Taker: 30,000 notional, fee 15.
  EXPECT_EQ(l.position, 30);
  EXPECT_EQ(l.cash, -30'015);
  EXPECT_EQ(l.fees, 15);
  l.fill(Side::Sell, 1010, 30, true, fees);  // Maker: 30,300, rebate 6.
  EXPECT_EQ(l.position, 0);
  EXPECT_EQ(l.cash, -30'015 + 30'300 + 6);
  EXPECT_EQ(l.fees, 9);
  EXPECT_EQ(l.maker_fills, 1U);
  EXPECT_EQ(l.taker_fills, 1U);
  EXPECT_EQ(l.bought, 30U);
  EXPECT_EQ(l.sold, 30U);
  EXPECT_EQ(l.equity(5000), 291);  // Flat, so the mark does not matter.
  EXPECT_EQ(l.gross(5000), 300);
}

TEST(LedgerTest, MarkToMarketOfAnOpenPosition) {
  Ledger l;
  l.fill(Side::Sell, 200, 5, false, FeeSchedule{});
  EXPECT_EQ(l.equity(200), 0);
  EXPECT_EQ(l.equity(190), 50);  // Short gains when the price falls.
  EXPECT_EQ(l.equity(210), -50);
}

TEST(LedgerTest, TradesBetweenTradersConserveCashAndUnits) {
  // Every fill debits one side and credits the other. With fees, the venue's
  // account is the third party: traders' cash plus the fees sums to zero.
  const FeeSchedule fees{.maker_bps = -1, .taker_bps = 3};
  std::vector<Ledger> traders(4);
  std::int64_t venue = 0;
  Rng rng(1);
  for (int i = 0; i < 10'000; ++i) {
    const auto maker = rng.below(4), taker = (maker + 1 + rng.below(3)) % 4;
    const auto side = rng.below(2) ? Side::Buy : Side::Sell;
    const auto other = side == Side::Buy ? Side::Sell : Side::Buy;
    const auto price = static_cast<Price>(rng.between(1, kMaxPrice));
    const auto qty = static_cast<Quantity>(rng.between(1, 1000));
    traders[taker].fill(side, price, qty, false, fees);
    traders[maker].fill(other, price, qty, true, fees);
    venue += fees.charge(price, qty, false) + fees.charge(price, qty, true);
  }
  std::int64_t cash = 0, units = 0, paid = 0;
  for (const auto& t : traders) {
    cash += t.cash;
    units += t.position;
    paid += t.fees;
  }
  EXPECT_EQ(units, 0);
  EXPECT_EQ(paid, venue);
  EXPECT_EQ(cash + venue, 0);
}

NewOrder ioc(OrderId id, Side side, Price price, Quantity qty) {
  return NewOrder{id, 1, side, OrderType::Limit, TimeInForce::IOC, price, qty, 5};
}

TEST(Tracker, IocLifecycleBooksTakerFillsAndResidualCancel) {
  OrderTracker t;
  Ledger l;
  const FeeSchedule fees{.taker_bps = 10};
  t.sent(ioc(7, Side::Buy, 1000, 10));
  EXPECT_EQ(t.open(Side::Buy), 10);
  EXPECT_TRUE(t.on(Accepted{7, 1}, l, fees));
  EXPECT_TRUE(t.find(7)->acked);
  EXPECT_TRUE(t.on(Fill{99, 7, 1, 998, 4}, l, fees));
  EXPECT_EQ(t.open(Side::Buy), 6);
  EXPECT_EQ(l.position, 4);
  EXPECT_EQ(l.cash, -(998 * 4) - 4);  // 3,992 * 10 bps = 3.992 -> 4.
  EXPECT_EQ(l.taker_fills, 1U);
  EXPECT_TRUE(t.on(Cancelled{7, 1, 6, Reason::Unfilled}, l, fees));
  EXPECT_EQ(t.live(), 0U);
  EXPECT_EQ(t.open(Side::Buy), 0);
  EXPECT_EQ(t.cancels(), 1U);
}

TEST(Tracker, RestingOrderFilledAsMakerIsRetired) {
  OrderTracker t;
  Ledger l;
  t.sent(NewOrder{3, 1, Side::Sell, OrderType::Limit, TimeInForce::GTC, 1005, 5, 5});
  t.on(Accepted{3, 1}, l, {});
  t.on(Fill{3, 50, 1, 1005, 2}, l, {});
  EXPECT_EQ(t.open(Side::Sell), 3);
  t.on(Fill{3, 51, 1, 1005, 3}, l, {});
  EXPECT_EQ(t.live(), 0U);
  EXPECT_EQ(l.position, -5);
  EXPECT_EQ(l.maker_fills, 2U);
}

TEST(Tracker, RejectsReleaseExposureAndCountByReason) {
  OrderTracker t;
  Ledger l;
  auto fok = ioc(8, Side::Sell, 990, 20);
  fok.tif = TimeInForce::FOK;
  t.sent(fok);
  t.sent(ioc(9, Side::Sell, 990, 5));
  EXPECT_EQ(t.open(Side::Sell), 25);
  EXPECT_TRUE(t.on(Rejected{8, 1, Reason::Unfilled}, l, {}));
  EXPECT_TRUE(t.on(Rejected{9, 1, Reason::Capacity}, l, {}));
  EXPECT_EQ(t.open(Side::Sell), 0);
  EXPECT_EQ(t.rejects(Reason::Unfilled), 1U);
  EXPECT_EQ(t.rejects(Reason::Capacity), 1U);
  EXPECT_EQ(t.rejects(), 2U);
  EXPECT_EQ(l.position, 0);
}

TEST(Tracker, IgnoresOtherTradersEvents) {
  OrderTracker t;
  Ledger l;
  t.sent(ioc(1, Side::Buy, 100, 1));
  EXPECT_FALSE(t.on(Accepted{2, 1}, l, {}));
  EXPECT_FALSE(t.on(Fill{3, 4, 1, 100, 1}, l, {}));
  EXPECT_FALSE(t.on(Cancelled{5, 1, 1, Reason::User}, l, {}));
  EXPECT_FALSE(t.on(Rejected{6, 1, Reason::Invalid}, l, {}));
  EXPECT_FALSE(t.on(BookUpdate{1, Side::Buy, 100, 1, 100, 1}, l, {}));
  EXPECT_EQ(t.live(), 1U);
  EXPECT_EQ(l.position, 0);
}

TEST(Tracker, SelfTradeBooksBothSides) {
  OrderTracker t;
  Ledger l;
  const FeeSchedule fees{.maker_bps = -1, .taker_bps = 2};
  t.sent(NewOrder{1, 1, Side::Sell, OrderType::Limit, TimeInForce::GTC, 10'000, 1, 5});
  t.sent(ioc(2, Side::Buy, 10'000, 1));
  EXPECT_TRUE(t.on(Fill{1, 2, 1, 10'000, 1}, l, fees));
  EXPECT_EQ(l.position, 0);
  EXPECT_EQ(l.fees, 1);  // Taker 2 ticks, maker rebate 1.
  EXPECT_EQ(l.cash, -1);
}

TEST(Window, EmptyUntilHistoryCoversTheLookback) {
  PriceWindow w(1000);
  EXPECT_FALSE(w.move(5000));
  w.observe(100, 50);
  EXPECT_FALSE(w.move(1099));  // Oldest point is 999 old.
  ASSERT_TRUE(w.move(1100));
  EXPECT_EQ(*w.move(1100), 0);
}

TEST(Window, MoveIsLatestMinusPriceAtWindowStart) {
  PriceWindow w(1000);
  w.observe(0, 100);
  w.observe(400, 104);
  w.observe(900, 103);
  w.observe(1500, 110);
  // At 1500 the window starts at 500; the price then was 104.
  EXPECT_EQ(*w.move(1500), 6);
  // At 1950 it starts at 950; the price then was 103.
  EXPECT_EQ(*w.move(1950), 7);
  EXPECT_EQ(w.size(), 2U);  // Older points pruned, reference kept.
  // Long after the last trade the window compares the last price with itself.
  EXPECT_EQ(*w.move(10'000), 0);
  EXPECT_EQ(*w.last(), 110);
}

TEST(Window, BoundaryPointCountsAsReference) {
  PriceWindow w(100);
  w.observe(0, 10);
  w.observe(100, 20);
  w.observe(150, 25);
  // At 200 the start is 100 exactly: the point at 100 is the reference.
  EXPECT_EQ(*w.move(200), 5);
}

TEST(Window, RefusesFutureObservationsAndDisorder) {
  PriceWindow w(100);
  w.observe(500, 10);
  EXPECT_THROW((void)w.move(499), std::logic_error);
  EXPECT_THROW(w.observe(400, 11), std::logic_error);
  EXPECT_THROW(PriceWindow(0), std::invalid_argument);
}

TEST(Window, MatchesBruteForceOnRandomHistory) {
  Rng rng(17);
  PriceWindow w(5000);
  struct P {
    Nanos at;
    Price price;
  };
  std::vector<P> all;
  Nanos t = 0, now = 0;
  for (int i = 0; i < 5000; ++i) {
    t += rng.between(0, 700);
    all.push_back({t, static_cast<Price>(rng.between(90, 110))});
    w.observe(all.back().at, all.back().price);
    now = std::max(now, t + rng.between(0, 300));
    // Brute force: latest at or before now, latest at or before now - 5000.
    std::optional<Price> ref, last;
    for (const auto& p : all) {
      if (p.at <= now - 5000) ref = p.price;
      if (p.at <= now) last = p.price;
    }
    const auto got = w.move(now);
    ASSERT_EQ(got.has_value(), ref.has_value()) << i;
    if (got) {
      ASSERT_EQ(*got, *last - *ref) << i;
    }
  }
}

// Participant 0 is a scripted market: a ladder of resting orders, then one
// sweep per step that trades a single level, so the trade prints walk
// `direction` ticks per step starting at 100 (up) or 99 (down).
struct Trend {
  int direction = +1;
  int steps = 10;
  Nanos start = 1'000'000;
  Nanos step = 200'000;
  Nanos feed = 5000, entry = 5000, response = 5000;

  std::vector<Links> links() const {
    const Links fast{.entry = DelayModel::constant(0), .response = DelayModel::constant(0),
                     .feed = DelayModel::constant(0)};
    const Links bot{.entry = DelayModel::constant(entry),
                    .response = DelayModel::constant(response),
                    .feed = DelayModel::constant(feed)};
    return {fast, bot};
  }
  void script(LatencySim& sim) const {
    OrderId id = 1;
    for (Price p = 100; p <= 130; ++p)
      sim.send(0, 0, NewOrder{id++, 1, Side::Sell, OrderType::Limit, TimeInForce::GTC, p, 1000, 9});
    for (Price p = 70; p <= 99; ++p)
      sim.send(0, 0, NewOrder{id++, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, p, 1000, 9});
    for (int k = 0; k < steps; ++k) {
      const bool up = direction > 0;
      const Price level = up ? 100 + k : 99 - k;
      sim.send(0, start + k * step,
               NewOrder{id++, 1, up ? Side::Buy : Side::Sell, OrderType::Limit,
                        TimeInForce::IOC, level, 1000, 9});
    }
  }
};

MomentumConfig bot_config() {
  return MomentumConfig{.account = 1,
                        .lookback = 300'000,
                        .threshold = 2,
                        .poll = 50'000,
                        .stop = 20'000'000,
                        .cooldown = 250'000,
                        .clip = 10,
                        .max_position = 30,
                        .slippage = 2,
                        .fees = FeeSchedule{.maker_bps = -1, .taker_bps = 3}};
}

std::vector<Nanos> print_times(const LatencySim& sim, ParticipantId p) {
  std::vector<Nanos> out;
  for (const auto& d : sim.deliveries())
    if (d.participant == p && d.route == Route::Public && std::holds_alternative<Fill>(d.event))
      out.push_back(d.at);
  return out;
}

TEST(Momentum, BuysARisingPriceAtTheDeliveryTimeOfTheSignal) {
  Trend trend;
  LatencySim sim(SimConfig{}, trend.links());
  MomentumBot bot(bot_config());
  sim.attach(1, bot);
  trend.script(sim);
  sim.run();

  ASSERT_FALSE(bot.decisions().empty());
  const auto& first = bot.decisions().front();
  EXPECT_EQ(first.order.side, Side::Buy);
  EXPECT_EQ(first.move, 2);
  // The signal fires the instant the third print (102) reaches the bot.
  const auto prints = print_times(sim, 1);
  ASSERT_GE(prints.size(), 3U);
  EXPECT_EQ(first.decided, prints[2]);
  EXPECT_EQ(first.decided, trend.start + 2 * trend.step + trend.feed);
  EXPECT_EQ(first.sent, first.decided);
  EXPECT_EQ(first.order.price, 104);  // Last 102 + slippage 2.
  EXPECT_EQ(first.order.tif, TimeInForce::IOC);

  // Every bot order reached the matcher one entry delay after it was sent.
  for (const auto& r : sim.requests()) {
    if (r.participant == 1) {
      EXPECT_EQ(r.arrived, r.sent + trend.entry);
    }
  }

  EXPECT_GT(bot.ledger().position, 0);
  EXPECT_LE(bot.ledger().position, 30);
  EXPECT_GT(bot.risk_refusals(), 0U);  // The limit stopped further buying.
  EXPECT_EQ(bot.ledger().taker_fills, bot.ledger().maker_fills + bot.ledger().taker_fills);
  EXPECT_GT(bot.ledger().fees, 0);
  EXPECT_TRUE(sim.engine().valid());
}

TEST(Momentum, SellsAFallingPrice) {
  Trend trend{.direction = -1};
  LatencySim sim(SimConfig{}, trend.links());
  MomentumBot bot(bot_config());
  sim.attach(1, bot);
  trend.script(sim);
  sim.run();
  ASSERT_FALSE(bot.decisions().empty());
  for (const auto& d : bot.decisions()) EXPECT_EQ(d.order.side, Side::Sell);
  EXPECT_LT(bot.ledger().position, 0);
  EXPECT_GE(bot.ledger().position, -30);
}

TEST(Momentum, FlatMarketNeverTrades) {
  Trend trend{.steps = 1};
  LatencySim sim(SimConfig{}, trend.links());
  MomentumBot bot(bot_config());
  sim.attach(1, bot);
  trend.script(sim);
  sim.run(5'000'000);
  EXPECT_TRUE(bot.decisions().empty());
  EXPECT_EQ(bot.ledger().position, 0);
}

TEST(Momentum, ThinkTimeDelaysTheSendNotTheDecision) {
  Trend trend;
  auto config = bot_config();
  config.think = 7000;
  LatencySim sim(SimConfig{}, trend.links());
  MomentumBot bot(config);
  sim.attach(1, bot);
  trend.script(sim);
  sim.run();
  ASSERT_FALSE(bot.decisions().empty());
  for (const auto& d : bot.decisions()) EXPECT_EQ(d.sent, d.decided + 7000);
}

TEST(Momentum, CooldownSpacesOrders) {
  Trend trend{.steps = 30};
  auto config = bot_config();
  config.max_position = 1000;
  LatencySim sim(SimConfig{}, trend.links());
  MomentumBot bot(config);
  sim.attach(1, bot);
  trend.script(sim);
  sim.run();
  ASSERT_GE(bot.decisions().size(), 5U);
  for (std::size_t i = 1; i < bot.decisions().size(); ++i)
    EXPECT_GE(bot.decisions()[i].decided - bot.decisions()[i - 1].decided, config.cooldown);
}

TEST(Momentum, PollingStopsSoAnUnboundedRunEnds) {
  Trend trend;
  LatencySim sim(SimConfig{}, trend.links());
  MomentumBot bot(bot_config());
  sim.attach(1, bot);
  trend.script(sim);
  const auto end = sim.run();
  EXPECT_LE(end, bot_config().stop + 1'000'000);
  EXPECT_FALSE(sim.step());
}

TEST(Momentum, RejectsInvalidConfiguration) {
  auto c = bot_config();
  c.tif = TimeInForce::GTC;
  EXPECT_THROW(MomentumBot{c}, std::invalid_argument);
  c = bot_config();
  c.max_position = c.clip - 1;
  EXPECT_THROW(MomentumBot{c}, std::invalid_argument);
  c = bot_config();
  c.lookback = 0;
  EXPECT_THROW(MomentumBot{c}, std::invalid_argument);
}

TEST(MomentumRejects, StaleFokIsRejectedAndReleasesExposure) {
  // With no slippage the bot bids exactly the last print, but that level was
  // swept away to make the print, so every FOK finds nothing at its price.
  Trend trend;
  auto config = bot_config();
  config.tif = TimeInForce::FOK;
  config.slippage = 0;
  LatencySim sim(SimConfig{}, trend.links());
  MomentumBot bot(config);
  sim.attach(1, bot);
  trend.script(sim);
  sim.run();
  ASSERT_GE(bot.decisions().size(), 3U);
  EXPECT_EQ(bot.orders().rejects(Reason::Unfilled), bot.decisions().size());
  EXPECT_EQ(bot.orders().live(), 0U);
  EXPECT_EQ(bot.orders().open(Side::Buy), 0);
  EXPECT_EQ(bot.ledger().position, 0);
  // Released exposure means the limit never had to refuse.
  EXPECT_EQ(bot.risk_refusals(), 0U);
}

TEST(MomentumRejects, FokWithSlippageFillsInFull) {
  Trend trend;
  auto config = bot_config();
  config.tif = TimeInForce::FOK;
  LatencySim sim(SimConfig{}, trend.links());
  MomentumBot bot(config);
  sim.attach(1, bot);
  trend.script(sim);
  sim.run();
  EXPECT_EQ(bot.orders().rejects(), 0U);
  EXPECT_EQ(bot.ledger().position % config.clip, 0);
  EXPECT_GT(bot.ledger().position, 0);
}

TEST(MomentumRejects, DuplicateIdIsRejectedAndTheBotCarriesOn) {
  // The bot's id range starts on the market's resting bid at 99 (id 61),
  // which a rising market never touches, so its first order is a duplicate.
  // Its next ids reuse those of finished IOC sweeps, which the engine allows.
  Trend trend;
  auto config = bot_config();
  config.first_id = 61;
  LatencySim sim(SimConfig{}, trend.links());
  MomentumBot bot(config);
  sim.attach(1, bot);
  trend.script(sim);
  sim.run();
  ASSERT_GE(bot.decisions().size(), 2U);
  EXPECT_EQ(bot.decisions().front().order.id, 61U);
  EXPECT_EQ(bot.orders().rejects(Reason::Duplicate), 1U);
  EXPECT_GT(bot.ledger().position, 0);  // Later orders traded.
  EXPECT_EQ(bot.orders().live(), 0U);
}

// Like Trend, but from step `turn` on the sweeps go the other way, so the
// two markets share a past and differ only in their future.
void script_turning(LatencySim& sim, const Trend& t, int turn) {
  OrderId id = 1;
  for (Price p = 100; p <= 130; ++p)
    sim.send(0, 0, NewOrder{id++, 1, Side::Sell, OrderType::Limit, TimeInForce::GTC, p, 1000, 9});
  for (Price p = 70; p <= 99; ++p)
    sim.send(0, 0, NewOrder{id++, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, p, 1000, 9});
  for (int k = 0; k < t.steps; ++k) {
    const bool up = k < turn;
    const Price level = up ? 100 + k : 99 - (k - turn);
    sim.send(0, t.start + k * t.step,
             NewOrder{id++, 1, up ? Side::Buy : Side::Sell, OrderType::Limit, TimeInForce::IOC,
                      level, 1000, 9});
  }
}

std::vector<Decision> run_bot(int turn, const MomentumConfig& config, const Trend& t) {
  LatencySim sim(SimConfig{}, t.links());
  MomentumBot bot(config);
  sim.attach(1, bot);
  script_turning(sim, t, turn);
  sim.run();
  return bot.decisions();
}

TEST(MomentumNoLookahead, DecisionsBeforeTheFutureDivergesAreIdentical) {
  Trend t{.steps = 20};
  auto config = bot_config();
  config.max_position = 1000;
  for (int turn : {4, 7, 12}) {
    const auto straight = run_bot(t.steps, config, t);
    const auto turned = run_bot(turn, config, t);
    // The first differing request is sent at `cut`; the earliest the bot can
    // hear of it is one feed delay later (the market's own link is instant).
    const Nanos cut = t.start + turn * t.step;
    const Nanos horizon = cut + t.feed;
    std::vector<Decision> a, b;
    for (const auto& d : straight)
      if (d.decided < horizon) a.push_back(d);
    for (const auto& d : turned)
      if (d.decided < horizon) b.push_back(d);
    EXPECT_FALSE(a.empty()) << "turn=" << turn;
    EXPECT_EQ(a, b) << "turn=" << turn;
    // The futures really differ: after the turn the bot starts selling.
    EXPECT_NE(straight, turned) << "turn=" << turn;
    bool sold = false;
    for (const auto& d : turned) sold |= d.order.side == Side::Sell;
    EXPECT_TRUE(sold) << "turn=" << turn;
  }
}

TEST(MomentumNoLookahead, SlowerFeedDelaysEveryDecisionByTheSameAmount) {
  // With constant links, adding D to the feed delay shifts each signal by D:
  // the bot can only act on what it has received. Its orders are FOKs at the
  // swept price, always rejected, so it never trades and its own prints
  // cannot feed back into its signal.
  Trend fast, slow{.feed = 5000 + 30'000};
  auto config = bot_config();
  config.tif = TimeInForce::FOK;
  config.slippage = 0;
  config.max_position = 1000;
  config.cooldown = 0;
  config.poll = 1'000'000'000;  // Only trade prints trigger decisions.
  config.stop = 0;
  const auto a = run_bot(fast.steps, config, fast);
  const auto b = run_bot(slow.steps, config, slow);
  ASSERT_FALSE(a.empty());
  ASSERT_EQ(a.size(), b.size());
  for (std::size_t i = 0; i < a.size(); ++i) {
    EXPECT_EQ(b[i].decided - a[i].decided, 30'000) << i;
    EXPECT_EQ(b[i].move, a[i].move) << i;
  }
}

TEST(TrendMarket, FairValueIsSeededBoundedAndInterpolated) {
  FairValue a({.seed = 5}), b({.seed = 5}), c({.seed = 6});
  bool differs = false;
  for (Nanos t = 0; t < 200'000'000; t += 333'333) {
    const auto v = a.value(t);
    ASSERT_EQ(v, b.value(t));
    ASSERT_GE(v, 100);
    ASSERT_LE(v, 60'000);
    differs |= v != c.value(t);
  }
  EXPECT_TRUE(differs);
  EXPECT_EQ(FairValue({.seed = 9, .start = 777}).value(0), 777);
  // Within one segment the value moves monotonically with the drift.
  FairValue f({.seed = 3, .segment_min = 10'000'000, .segment_max = 10'000'000, .change = 50});
  const auto d = f.drift(1);
  for (Nanos t = 1; t < 9'999'999; t += 100'000) {
    if (d > 0) {
      EXPECT_LE(f.value(t), f.value(t + 100'000));
    } else if (d < 0) {
      EXPECT_GE(f.value(t), f.value(t + 100'000));
    }
  }
  EXPECT_THROW(FairValue({.segment_min = 0}), std::invalid_argument);
}

TEST(TrendMarket, TradesTrackTheFairValue) {
  FairValue fair({.seed = 2});
  const Links link{.entry = DelayModel::constant(2000), .response = DelayModel::constant(2000),
                   .feed = DelayModel::constant(2000)};
  LatencySim sim(SimConfig{.matching = DelayModel::constant(300)}, {link, link});
  QuotingAgent maker({.stop = 50'000'000}, fair);
  NoiseTaker taker({.stop = 50'000'000}, fair);
  sim.attach(0, maker);
  sim.attach(1, taker);
  sim.run();
  int trades = 0;
  std::int64_t worst = 0;
  for (const auto& d : sim.deliveries()) {
    if (d.participant != 0 || d.route != Route::Public) continue;
    if (const auto* f = std::get_if<Fill>(&d.event)) {
      ++trades;
      worst = std::max<std::int64_t>(worst, std::abs(f->price - fair.value(d.published)));
    }
  }
  EXPECT_GT(trades, 300);
  // Quotes are at most half_spread + levels ticks out and at most one
  // refresh (plus link delays) stale; fair value moves slowly.
  EXPECT_LE(worst, 8);
  EXPECT_TRUE(sim.engine().valid());
  EXPECT_GT(maker.ledger().maker_fills, 300U);
}

MomentumScenario noisy_scenario(std::uint64_t seed) {
  MomentumScenario s;
  s.seed = seed;
  s.market_seed = 4;
  s.duration = 60'000'000;
  s.regime = RegimeModel{.normal_min = 1'000'000, .normal_max = 4'000'000,
                         .slow_min = 100'000, .slow_max = 400'000, .slow_percent = 400};
  s.bot_feed.spike_ppm = 10'000;
  s.bot_feed.spike = 50'000;
  return s;
}

TEST(MomentumReplay, SameInputAndClockReproduceEveryDecision) {
  const auto a = noisy_scenario(9).run();
  const auto b = noisy_scenario(9).run();
  ASSERT_GT(a.bot->decisions().size(), 10U);
  EXPECT_EQ(a.bot->decisions(), b.bot->decisions());
  EXPECT_EQ(a.fingerprint(), b.fingerprint());
  EXPECT_EQ(a.bot->ledger().cash, b.bot->ledger().cash);
  EXPECT_EQ(a.bot->ledger().position, b.bot->ledger().position);
  EXPECT_EQ(a.bot->ledger().fees, b.bot->ledger().fees);
  EXPECT_TRUE(a.sim->engine().valid());
}

TEST(MomentumReplay, DifferentLinkSeedChangesTheRun) {
  const auto a = noisy_scenario(9).run();
  const auto b = noisy_scenario(10).run();
  EXPECT_NE(a.fingerprint(), b.fingerprint());
}

TEST(MomentumReplay, LedgerReconcilesWithTheEngineFills) {
  // Rebuild the bot's position and cash from the matcher's own fill list
  // (the public prints) and compare with what the bot booked from its
  // private fills: nothing lost, nothing double counted.
  const auto r = noisy_scenario(3).run();
  const auto& bot = *r.bot;
  std::map<OrderId, Side> ours;
  for (const auto& d : bot.decisions()) ours[d.order.id] = d.order.side;
  Ledger expected;
  const auto fees = bot.config().fees;
  for (const auto& d : r.sim->deliveries()) {
    if (d.participant != 0 || d.route != Route::Public) continue;
    const auto* f = std::get_if<Fill>(&d.event);
    if (!f) continue;
    if (auto it = ours.find(f->maker); it != ours.end())
      expected.fill(it->second, f->price, f->qty, true, fees);
    if (auto it = ours.find(f->taker); it != ours.end())
      expected.fill(it->second, f->price, f->qty, false, fees);
  }
  EXPECT_GT(expected.taker_fills, 0U);
  EXPECT_EQ(bot.ledger().position, expected.position);
  EXPECT_EQ(bot.ledger().cash, expected.cash);
  EXPECT_EQ(bot.ledger().fees, expected.fees);
  EXPECT_EQ(bot.ledger().position,
            static_cast<std::int64_t>(bot.ledger().bought) -
                static_cast<std::int64_t>(bot.ledger().sold));
  EXPECT_LE(std::abs(bot.ledger().position), bot.config().max_position);
  EXPECT_EQ(bot.orders().live(), 0U);  // Every IOC resolved by the end.
}

}  // namespace
}  // namespace ome::simtime
