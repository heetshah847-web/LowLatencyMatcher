#include <gtest/gtest.h>

#include <optional>
#include <vector>

#include "ome/protocol/codec.hpp"
#include "ome/sim/replay.hpp"
#include "ome/sim/simulation.hpp"

namespace ome::sim {
namespace {

MakerScenario scenario(std::uint64_t seed) {
  MakerScenario s;
  s.periods = {{Regime::Balanced, 400}, {Regime::Buying, 800}, {Regime::Balanced, 300},
               {Regime::Selling, 800}};
  s.flow.take_percent = 40;
  s.flow.bias_percent = 90;
  s.quote.limit = 40;
  s.quote.skew = 40;
  s.fees = {-2, 4};
  s.seed = seed;
  return s;
}

// The stream goes through the binary wire format, as a recorded file would.
std::vector<Bytes> record(const MakerScenario& s, Report& report) {
  std::vector<Bytes> frames;
  report = simulate(s, [&](const Request& r) {
    frames.push_back(encode(frame_of(frames.size() + 1, r)));
  });
  return frames;
}

ReplayResult replay_frames(const MakerScenario& s, const std::vector<Bytes>& frames,
                           const std::vector<std::uint64_t>& at) {
  AccountReplay account(s.flow.symbol, s.bot, s.fees, s.quote.start);
  std::size_t i = 0;
  return replay(account, 1 << 16, at, [&]() -> std::optional<Request> {
    if (i == frames.size()) return std::nullopt;
    const auto frame = decode(frames[i++]);
    if (!frame) throw std::runtime_error("bad frame");
    return request_of(*frame);
  });
}

// Done when: a replay reports inventory, fills, spread captured, fees and
// mark-to-market P&L, including periods with one-sided flow. The replay
// knows only the stream and the account number, yet must reproduce the
// live run's checkpoints exactly.
TEST(Replay, ReproducesEveryLiveCheckpoint) {
  for (std::uint64_t seed = 1; seed <= 6; ++seed) {
    const auto s = scenario(seed);
    Report live;
    const auto frames = record(s, live);
    std::vector<std::uint64_t> at;
    for (const auto& c : live.checkpoints) at.push_back(c.requests);
    const auto r = replay_frames(s, frames, at);
    ASSERT_EQ(r.points.size(), live.checkpoints.size() + 1) << seed;
    for (std::size_t i = 0; i < live.checkpoints.size(); ++i) {
      const auto& c = live.checkpoints[i];
      const auto& p = r.points[i];
      EXPECT_EQ(p.requests, c.requests) << seed << ' ' << i;
      EXPECT_EQ(p.ledger, c.ledger) << seed << ' ' << i;
      EXPECT_EQ(p.mark, c.mark) << seed << ' ' << i;
      EXPECT_EQ(p.min_position, c.min_position) << seed << ' ' << i;
      EXPECT_EQ(p.max_position, c.max_position) << seed << ' ' << i;
    }
    // The withdrawal at the end trades nothing and leaves only background.
    EXPECT_EQ(r.points.back().ledger, live.checkpoints.back().ledger);
    EXPECT_EQ(r.requests, live.requests);
    EXPECT_EQ(r.events, live.events);
    EXPECT_EQ(r.rejects, 0U);
    EXPECT_TRUE(r.book_valid);
  }
}

TEST(Replay, OneSidedPeriodsShowInTheReplayedLedger) {
  const auto s = scenario(3);
  Report live;
  const auto frames = record(s, live);
  std::vector<std::uint64_t> at;
  for (const auto& c : live.checkpoints) at.push_back(c.requests);
  const auto r = replay_frames(s, frames, at);
  // Buying flow lifts the bot's offer: it goes short. Selling makes it long.
  EXPECT_EQ(r.points[1].min_position, -s.quote.limit);
  EXPECT_EQ(r.points[3].max_position, s.quote.limit);
  EXPECT_GT(r.points[1].ledger.one_sided, r.points[0].ledger.one_sided);
}

TEST(Replay, ChecksAtAnyRequestCount) {
  const auto s = scenario(9);
  Report live;
  const auto frames = record(s, live);
  const auto r = replay_frames(s, frames, {1, 2, 1000, 1000, frames.size()});
  ASSERT_EQ(r.points.size(), 6U);
  EXPECT_EQ(r.points[0].requests, 1U);
  // A repeated checkpoint has the same ledger and an empty position range.
  EXPECT_EQ(r.points[2].ledger, r.points[3].ledger);
  EXPECT_EQ(r.points[3].requests, 1000U);
  EXPECT_EQ(r.points[3].min_position, r.points[3].max_position);
  EXPECT_EQ(r.points[4].requests, frames.size());
  EXPECT_EQ(r.points[5].ledger, r.points[4].ledger);
}

TEST(Replay, IgnoresOtherAccounts) {
  const auto s = scenario(2);
  Report live;
  const auto frames = record(s, live);
  auto other = s;
  other.bot = 77;  // Nobody trades on this account.
  const auto r = replay_frames(other, frames, {});
  EXPECT_EQ(r.points.back().ledger, Ledger{});
}

}  // namespace
}  // namespace ome::sim
