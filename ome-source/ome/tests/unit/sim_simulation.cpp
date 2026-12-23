#include <gtest/gtest.h>

#include <vector>

#include "ome/sim/simulation.hpp"

namespace ome::sim {
namespace {

// Heavy one-sided pressure: 45% of requests take, 95% of those from one side.
MakerScenario pressure() {
  MakerScenario s;
  s.periods = {{Regime::Balanced, 500}, {Regime::Selling, 1500}, {Regime::Buying, 1500}};
  s.flow.take_percent = 45;
  s.flow.bias_percent = 95;
  s.quote.limit = 50;
  s.quote.skew = 50;
  s.fees = {-1, 3};
  return s;
}

TEST(Simulation, SameSeedSameRunAndStream) {
  const auto s = pressure();
  std::vector<Request> a, b;
  const auto ra = simulate(s, [&](const Request& r) { a.push_back(r); });
  const auto rb = simulate(s, [&](const Request& r) { b.push_back(r); });
  EXPECT_EQ(ra, rb);
  EXPECT_EQ(a, b);
  EXPECT_EQ(a.size(), ra.requests);
  auto other = s;
  other.seed = 43;
  EXPECT_NE(simulate(other).checkpoints, ra.checkpoints);
}

// Done when: a replay reports inventory, fills, spread, fees and P&L,
// including periods with one-sided flow. Here: the inventory limit holds
// through them and each one drives the bot to the limit on its side.
TEST(Simulation, HardLimitHoldsThroughOneSidedFlow) {
  const auto s = pressure();
  const auto r = simulate(s);
  ASSERT_TRUE(r.book_valid);
  EXPECT_EQ(r.rejects, 0U);
  EXPECT_LE(r.worst_long, s.quote.limit);
  EXPECT_GE(r.worst_short, -s.quote.limit);
  ASSERT_EQ(r.checkpoints.size(), 3U);
  const auto& balanced = r.checkpoints[0];
  const auto& selling = r.checkpoints[1];
  const auto& buying = r.checkpoints[2];
  EXPECT_EQ(selling.max_position, s.quote.limit);  // Sellers fill its bid.
  EXPECT_EQ(buying.min_position, -s.quote.limit);  // Buyers lift its offer.
  EXPECT_LT(selling.fundamental, s.flow.start);
  EXPECT_GT(buying.fundamental, selling.fundamental);
  for (const auto& c : r.checkpoints) {
    EXPECT_GE(c.min_position, -s.quote.limit);
    EXPECT_LE(c.max_position, s.quote.limit);
    EXPECT_EQ(c.ledger.unmarked, 0U);
  }
  // Takers emptied one side of the book at times: those fills were measured
  // against the last trade instead of a mid.
  EXPECT_GT(buying.ledger.one_sided, selling.ledger.one_sided);
  EXPECT_GT(selling.ledger.one_sided, balanced.ledger.one_sided);
  // One-sided flow costs money: inventory losses outweigh the extra spread.
  const auto balanced_rate = balanced.ledger.pnl(balanced.mark) / 500;
  const auto selling_rate = (selling.ledger.pnl(selling.mark) - balanced.ledger.pnl(balanced.mark)) / 1500;
  EXPECT_LT(selling_rate, balanced_rate);
}

// The bot's ledger must agree with an independent pass over the engine's
// fills for its order ids.
TEST(Simulation, LedgerReconcilesWithEngineFills) {
  for (std::uint64_t seed = 1; seed <= 5; ++seed) {
    auto s = pressure();
    s.seed = seed;
    std::vector<Request> stream;
    const auto r = simulate(s, [&](const Request& q) { stream.push_back(q); });
    RecordingSink sink;
    MatchingEngine<RecordingSink> engine(sink, 1 << 16);
    std::unordered_map<OrderId, Side> mine;
    for (const auto& q : stream) {
      if (const auto* n = std::get_if<NewOrder>(&q); n && n->account == s.bot)
        mine.emplace(n->id, n->side);
      engine.process(q);
    }
    std::int64_t position = 0;
    Money cash = 0, fees = 0;
    std::uint64_t fills = 0;
    for (const auto& e : sink.events) {
      const auto* f = std::get_if<Fill>(&e);
      if (!f) continue;
      const bool maker = mine.contains(f->maker);
      if (!maker && !mine.contains(f->taker)) continue;
      const auto side = mine.at(maker ? f->maker : f->taker);
      const auto units = static_cast<std::int64_t>(f->qty);
      position += side == Side::Buy ? units : -units;
      cash += (side == Side::Buy ? -1 : 1) * money(f->price) * units;
      fees += (maker ? s.fees.maker : s.fees.taker) * units;
      ++fills;
    }
    const auto& last = r.checkpoints.back().ledger;
    EXPECT_EQ(position, last.position) << seed;
    EXPECT_EQ(cash, last.cash) << seed;
    EXPECT_EQ(fees, last.fees) << seed;
    EXPECT_EQ(fills, last.fills) << seed;
    EXPECT_EQ(last.maker_fills, last.fills) << "the bot only posts";
    // After the final withdrawal nothing of the bot's rests.
    for (const auto& [id, side] : mine) EXPECT_FALSE(engine.find(id)) << id;
  }
}

TEST(Simulation, CheckpointsAdvance) {
  const auto r = simulate(pressure());
  std::uint64_t requests = 0, fills = 0;
  for (const auto& c : r.checkpoints) {
    EXPECT_GT(c.requests, requests);
    EXPECT_GE(c.ledger.fills, fills);
    requests = c.requests;
    fills = c.ledger.fills;
  }
  EXPECT_LE(r.requests - requests, 2U);  // Only the withdrawal follows.
}

TEST(Simulation, ValidatesScenario) {
  EXPECT_TRUE(valid(pressure()));
  auto s = pressure();
  s.periods.clear();
  EXPECT_FALSE(valid(s));
  s = pressure();
  s.bot = s.flow.first_account;  // Shares an account with the background.
  EXPECT_FALSE(valid(s));
  s = pressure();
  s.requote_every = 0;
  EXPECT_FALSE(valid(s));
  s = pressure();
  s.periods[1].steps = 0;
  EXPECT_FALSE(valid(s));
}

}  // namespace
}  // namespace ome::sim
