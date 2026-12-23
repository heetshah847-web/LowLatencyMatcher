#include <gtest/gtest.h>

#include <cstdint>
#include <tuple>
#include <vector>

#include "ome/raft/sim.hpp"

namespace ome::raft {
namespace {
std::vector<std::byte> cmd(std::uint64_t v) {
  std::vector<std::byte> out(8);
  for (auto& b : out) {
    b = std::byte(v & 0xff);
    v >>= 8;
  }
  return out;
}

using Trace = std::vector<std::tuple<std::uint64_t, NodeId, Index, Term>>;

// A lossy, duplicating, reordering run with a crash and a partition.
Trace chaotic_run(std::uint64_t seed, NetStats* stats = nullptr) {
  Cluster c(5, seed, {}, {1, 6, 100, 50});
  Trace trace;
  c.on_apply = [&](NodeId id, Index i, const Entry& e) { trace.emplace_back(c.now(), id, i, e.term); };
  for (std::uint64_t t = 0; t < 1500; ++t) {
    if (t % 7 == 0) (void)c.propose(cmd(t));
    if (t == 300) c.crash(1);
    if (t == 500) c.partition({{0, 2}});
    if (t == 800) {
      c.heal();
      c.restart(1);
    }
    c.step();
  }
  if (stats) *stats = c.stats();
  return trace;
}

TEST(RaftSim, ElectsALeaderAndEveryNodeApplies) {
  Cluster c(3, 1);
  ASSERT_TRUE(c.run_until([&] { return c.leader().has_value(); }, 200));
  for (std::uint64_t i = 0; i < 10; ++i) ASSERT_TRUE(c.propose(cmd(i)));
  std::vector<Index> applied(3);
  c.on_apply = [&](NodeId id, Index i, const Entry&) { applied[id] = i; };
  ASSERT_TRUE(c.run_until([&] { return applied == std::vector<Index>(3, 11); }, 200));
  EXPECT_EQ(c.stats().dropped, 0u);
  EXPECT_EQ(c.stats().sent, c.stats().delivered + c.in_flight());
}

TEST(RaftSim, SameSeedReplaysExactly) {
  NetStats a{};
  NetStats b{};
  auto first = chaotic_run(42, &a);
  auto second = chaotic_run(42, &b);
  EXPECT_FALSE(first.empty());
  EXPECT_EQ(first, second);
  EXPECT_EQ(a.sent, b.sent);
  EXPECT_GT(a.dropped, 0u);
  EXPECT_GT(a.duplicated, 0u);
  EXPECT_NE(first, chaotic_run(43));
}

TEST(RaftSim, PartitionStopsDeliveryUntilHealed) {
  Cluster c(3, 5);
  ASSERT_TRUE(c.run_until([&] { return c.leader().has_value(); }, 200));
  const auto lead = *c.leader();
  c.isolate(lead);
  EXPECT_FALSE(c.linked(lead, (lead + 1) % 3));
  ASSERT_TRUE(c.propose(cmd(1), lead));
  // The rest elect a new leader in a higher term; the old one does not know.
  ASSERT_TRUE(c.run_until(
      [&] {
        auto l = c.leader();
        return l && *l != lead;
      },
      300));
  EXPECT_EQ(c.node(lead).role(), Role::Leader);
  c.heal();
  ASSERT_TRUE(c.run_until([&] { return c.node(lead).role() == Role::Follower; }, 100));
}

TEST(RaftSim, CrashKeepsStorageAndRestartRejoins) {
  Cluster c(3, 9);
  ASSERT_TRUE(c.run_until([&] { return c.leader().has_value(); }, 200));
  const auto lead = *c.leader();
  ASSERT_TRUE(c.propose(cmd(1)));
  c.run(30);
  const auto term = c.node(lead).term();
  c.crash(lead);
  EXPECT_FALSE(c.alive(lead));
  EXPECT_THROW((void)c.node(lead), std::logic_error);
  ASSERT_TRUE(c.run_until([&] { return c.leader().has_value(); }, 300));
  c.restart(lead);
  EXPECT_GE(c.node(lead).term(), term);
  EXPECT_EQ(c.node(lead).log().last_index(), 2u);
  ASSERT_TRUE(c.propose(cmd(2)));
  ASSERT_TRUE(c.run_until([&] { return c.node(lead).commit_index() >= 4; }, 300));
}

TEST(RaftSim, RejectsBadNetConfig) {
  EXPECT_THROW(Cluster(3, 1, {}, {0, 1, 0, 0}), std::invalid_argument);
  EXPECT_THROW(Cluster(3, 1, {}, {3, 2, 0, 0}), std::invalid_argument);
  EXPECT_THROW(Cluster(3, 1, {}, {1, 2, 1001, 0}), std::invalid_argument);
}
}  // namespace
}  // namespace ome::raft
