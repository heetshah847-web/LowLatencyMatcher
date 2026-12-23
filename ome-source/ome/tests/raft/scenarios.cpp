// The P47 "done when" conditions as fixed scenarios on the simulator, with
// the safety checker attached to every step.
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "ome/raft/checker.hpp"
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

// Every live node holds the leader's whole log and has committed all of it.
bool converged(Cluster& c) {
  auto lead = c.leader();
  if (!lead) return false;
  const auto& log = c.node(*lead).log();
  for (NodeId i = 0; i < c.size(); ++i) {
    if (!c.alive(i)) continue;
    const auto& n = c.node(i);
    if (n.log() != log || n.commit_index() != log.last_index()) return false;
  }
  return true;
}

struct Fixture {
  Fixture(std::size_t n, std::uint64_t seed, NetConfig net = {})
      : cluster(n, seed, {}, net), checker(n) {
    attach(cluster, checker);
  }
  NodeId elect() {
    EXPECT_TRUE(cluster.run_until([&] { return cluster.leader().has_value(); }, 500));
    return *cluster.leader();
  }
  // Proposes 'count' commands to the leader and waits until it commits them.
  void commit(std::uint64_t first, std::uint64_t count) {
    std::optional<Index> last;
    for (auto v = first; v < first + count; ++v) last = cluster.propose(cmd(v));
    ASSERT_TRUE(last);
    const auto lead = *cluster.leader();
    ASSERT_TRUE(cluster.run_until([&] { return cluster.node(lead).commit_index() >= *last; }, 500));
  }
  Cluster cluster;
  SafetyChecker checker;
};

TEST(RaftScenario, MinorityCannotCommit) {
  Fixture f(5, 11);
  auto& c = f.cluster;
  const auto old = f.elect();
  f.commit(0, 5);
  const auto base = c.node(old).commit_index();
  const auto old_term = c.node(old).term();
  const NodeId buddy = (old + 1) % 5;
  c.partition({{old, buddy}});
  for (std::uint64_t v = 100; v < 110; ++v) ASSERT_TRUE(c.propose(cmd(v), old));
  const auto stranded = c.node(old).log().last_index();
  c.run(400);
  // The minority replicated the entries between themselves but cannot commit.
  EXPECT_EQ(c.node(buddy).log().last_index(), stranded);
  EXPECT_EQ(c.node(old).commit_index(), base);
  EXPECT_LE(c.node(buddy).commit_index(), base);
  EXPECT_EQ(c.node(old).role(), Role::Leader);  // it still believes it leads
  EXPECT_FALSE(f.checker.committed() >= base + 1 &&
               f.checker.committed_entry(base + 1).term == old_term);
  // The majority moved on in a later term and commits.
  auto lead = c.leader();
  ASSERT_TRUE(lead);
  ASSERT_NE(*lead, old);
  ASSERT_GT(c.node(*lead).term(), old_term);
  f.commit(200, 5);
  // After healing, the stranded entries are discarded everywhere.
  c.heal();
  ASSERT_TRUE(c.run_until([&] { return converged(c); }, 500));
  const auto& final_log = c.node(old).log();
  for (Index i = base + 1; i <= final_log.last_index(); ++i)
    EXPECT_NE(final_log.at(i).term, old_term) << "stranded entry survived at " << i;
  EXPECT_TRUE(f.checker.ok()) << f.checker.violation();
}

TEST(RaftScenario, StaleCandidateCannotDisplaceUpToDateLog) {
  Fixture f(3, 23);
  auto& c = f.cluster;
  const auto lead = f.elect();
  const NodeId behind = (lead + 1) % 3;
  const NodeId current = (lead + 2) % 3;
  c.isolate(behind);
  f.commit(0, 10);
  // Let the isolated node time out many times so its term runs ahead.
  c.run(300);
  ASSERT_GT(c.node(behind).term(), c.node(current).term());
  ASSERT_LT(c.node(behind).log().last_index(), c.node(current).log().last_index());
  const auto committed = f.checker.committed();
  // The leader dies; only the stale node and the up-to-date node remain.
  c.crash(lead);
  c.heal();
  bool stale_led = false;
  c.after_step = [&, check = c.after_step] {
    check();
    stale_led |= c.alive(behind) && c.node(behind).role() == Role::Leader;
  };
  ASSERT_TRUE(c.run_until([&] { return c.leader() == current; }, 1000));
  EXPECT_FALSE(stale_led);
  // Its higher term forced the up-to-date node to a higher term, but no
  // committed entry was lost.
  EXPECT_GE(c.node(current).term(), c.node(behind).term());
  ASSERT_TRUE(c.run_until([&] { return converged(c); }, 500));
  EXPECT_GE(f.checker.committed(), committed);
  EXPECT_TRUE(f.checker.ok()) << f.checker.violation();
}

TEST(RaftScenario, HealedClusterConvergesOnCommittedPrefix) {
  Fixture f(5, 37, {1, 5, 100, 50});
  auto& c = f.cluster;
  f.elect();
  // Rolling partitions and crashes under 10% loss, with steady proposals.
  const std::vector<std::vector<std::vector<NodeId>>> splits{
      {{0, 1}}, {{2, 3, 4}}, {{0}, {1, 2}}, {{4}}, {{1, 3}, {0, 2}}};
  for (std::uint64_t t = 0; t < 3000; ++t) {
    if (t % 3 == 0) (void)c.propose(cmd(t));
    if (t % 250 == 0) c.partition(splits[t / 250 % splits.size()]);
    if (t % 700 == 300) c.crash(t / 700 % 5);
    if (t % 700 == 600) c.restart(t / 700 % 5);
    c.step();
  }
  for (NodeId i = 0; i < 5; ++i) c.restart(i);
  c.heal();
  c.set_net({});
  const auto before = f.checker.committed();
  ASSERT_TRUE(c.run_until([&] { return converged(c); }, 1000));
  // Every node holds the identical committed prefix, and nothing committed
  // before healing changed.
  const auto& log = c.node(0).log();
  ASSERT_GE(log.last_index(), before);
  for (Index i = 1; i <= before; ++i) EXPECT_EQ(log.at(i), f.checker.committed_entry(i));
  EXPECT_GT(before, 100u);
  EXPECT_TRUE(f.checker.ok()) << f.checker.violation();
}

TEST(RaftScenario, WholeClusterRestartKeepsCommittedEntries) {
  Fixture f(3, 41);
  auto& c = f.cluster;
  f.elect();
  f.commit(0, 20);
  const auto committed = f.checker.committed();
  const auto term = c.node(*c.leader()).term();
  for (NodeId i = 0; i < 3; ++i) c.crash(i);
  c.run(50);
  for (NodeId i = 0; i < 3; ++i) {
    c.restart(i);
    EXPECT_GE(c.node(i).term(), term);
  }
  f.elect();
  EXPECT_GT(c.node(*c.leader()).term(), term);
  f.commit(100, 5);
  ASSERT_TRUE(c.run_until([&] { return converged(c); }, 500));
  for (Index i = 1; i <= committed; ++i)
    EXPECT_EQ(c.node(0).log().at(i), f.checker.committed_entry(i));
  EXPECT_TRUE(f.checker.ok()) << f.checker.violation();
}

TEST(RaftScenario, LeaderCrashFailsOverAndRepairsLog) {
  Fixture f(5, 53);
  auto& c = f.cluster;
  const auto old = f.elect();
  f.commit(0, 5);
  // Uncommitted tail on the old leader only, then it dies.
  c.partition({{old}});
  for (std::uint64_t v = 50; v < 55; ++v) (void)c.propose(cmd(v), old);
  c.step();
  c.crash(old);
  c.heal();
  ASSERT_TRUE(c.run_until([&] { return c.leader().has_value(); }, 500));
  f.commit(60, 5);
  c.restart(old);
  ASSERT_TRUE(c.run_until([&] { return converged(c); }, 500));
  EXPECT_TRUE(f.checker.ok()) << f.checker.violation();
}
}  // namespace
}  // namespace ome::raft
