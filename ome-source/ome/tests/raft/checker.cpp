#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "ome/raft/checker.hpp"

namespace ome::raft {
namespace {
Log log_of(std::initializer_list<std::pair<Term, unsigned char>> entries) {
  Log log;
  for (auto [t, b] : entries) log.append(Entry{t, {std::byte{b}}});
  return log;
}

TEST(RaftChecker, FlagsTwoLeadersInOneTerm) {
  SafetyChecker c(3);
  Log empty;
  std::vector<NodeView> v{{0, Role::Leader, 2, 0, &empty}, {1, Role::Follower, 2, 0, &empty}};
  c.check(v);
  EXPECT_TRUE(c.ok());
  v[1].role = Role::Leader;
  c.check(v);
  EXPECT_NE(c.violation().find("election safety"), std::string::npos);
}

TEST(RaftChecker, FlagsLogMatchingViolation) {
  SafetyChecker c(2);
  auto a = log_of({{1, 1}, {2, 2}});
  auto b = log_of({{1, 9}, {2, 2}});
  c.check(std::vector<NodeView>{{0, Role::Follower, 2, 0, &a}, {1, Role::Follower, 2, 0, &b}});
  EXPECT_NE(c.violation().find("log matching"), std::string::npos);
}

TEST(RaftChecker, DivergentUncommittedSuffixIsFine) {
  SafetyChecker c(2);
  auto a = log_of({{1, 1}, {2, 2}});
  auto b = log_of({{1, 1}, {3, 3}, {3, 4}});
  c.check(std::vector<NodeView>{{0, Role::Follower, 3, 1, &a}, {1, Role::Leader, 3, 1, &b}});
  EXPECT_TRUE(c.ok()) << c.violation();
}

TEST(RaftChecker, FlagsLeaderMissingACommittedEntry) {
  SafetyChecker c(3);
  auto full = log_of({{1, 1}, {1, 2}});
  auto shorter = log_of({{1, 1}});
  c.check(std::vector<NodeView>{{0, Role::Leader, 1, 2, &full}});
  ASSERT_TRUE(c.ok());
  EXPECT_EQ(c.committed(), 2u);
  // A stale leader of the same term may lag; a later-term leader may not.
  c.check(std::vector<NodeView>{{1, Role::Follower, 1, 0, &shorter}});
  ASSERT_TRUE(c.ok());
  c.check(std::vector<NodeView>{{1, Role::Leader, 2, 0, &shorter}});
  EXPECT_NE(c.violation().find("leader completeness"), std::string::npos);
}

TEST(RaftChecker, FlagsDifferentCommitAtSameIndex) {
  SafetyChecker c(2);
  auto a = log_of({{1, 1}});
  auto b = log_of({{2, 7}});
  c.check(std::vector<NodeView>{{0, Role::Follower, 2, 1, &a}});
  c.check(std::vector<NodeView>{{1, Role::Follower, 2, 1, &b}});
  EXPECT_NE(c.violation().find("committed a different entry"), std::string::npos);
}

TEST(RaftChecker, FlagsCommitMovingBackwardsUnlessRestarted) {
  SafetyChecker c(1);
  auto a = log_of({{1, 1}, {1, 2}});
  c.check(std::vector<NodeView>{{0, Role::Follower, 1, 2, &a}});
  c.on_restart(0);
  c.check(std::vector<NodeView>{{0, Role::Follower, 1, 0, &a}});
  EXPECT_TRUE(c.ok());
  c.check(std::vector<NodeView>{{0, Role::Follower, 1, 2, &a}});
  c.check(std::vector<NodeView>{{0, Role::Follower, 1, 1, &a}});
  EXPECT_NE(c.violation().find("backwards"), std::string::npos);
}

TEST(RaftChecker, FlagsStateMachineDivergence) {
  SafetyChecker c(2);
  c.on_apply(0, 1, Entry{1, {std::byte{1}}});
  c.on_apply(1, 1, Entry{1, {std::byte{1}}});
  EXPECT_TRUE(c.ok());
  c.on_apply(1, 3, Entry{1, {}});
  EXPECT_NE(c.violation().find("out of order"), std::string::npos);
  SafetyChecker d(2);
  d.on_apply(0, 1, Entry{1, {std::byte{1}}});
  d.on_apply(1, 1, Entry{2, {std::byte{1}}});
  EXPECT_NE(d.violation().find("state machine safety"), std::string::npos);
}

TEST(RaftChecker, ChaoticClusterStaysSafe) {
  Cluster cluster(5, 2024, {}, {1, 8, 150, 80});
  SafetyChecker checker(5);
  attach(cluster, checker);
  for (std::uint64_t t = 0; t < 4000 && checker.ok(); ++t) {
    if (t % 5 == 0) (void)cluster.propose({std::byte(t)});
    if (t % 400 == 100) cluster.crash(t / 400 % 5);
    if (t % 400 == 300) cluster.restart(t / 400 % 5);
    if (t % 900 == 450) cluster.partition({{0, 1}});
    if (t % 900 == 700) cluster.heal();
    cluster.step();
  }
  EXPECT_TRUE(checker.ok()) << checker.violation();
  EXPECT_GT(checker.committed(), 100u);
  EXPECT_GT(checker.leaders(), 1u);
}
}  // namespace
}  // namespace ome::raft
