#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <vector>

#include "ome/raft/node.hpp"

namespace ome::raft {
namespace {

struct Pair {
  std::vector<std::unique_ptr<MemoryStorage>> storage;
  std::vector<std::unique_ptr<Node>> nodes;
  explicit Pair(std::size_t n) {
    for (NodeId i = 0; i < n; ++i) {
      storage.push_back(std::make_unique<MemoryStorage>());
      nodes.push_back(
          std::make_unique<Node>(i, Config{.cluster_size = n}, *storage.back(), 50 + i));
    }
  }
  // Delivers everything, dropping messages to or from nodes not in 'live'.
  void settle(const std::vector<bool>& live) {
    for (bool moved = true; moved;) {
      moved = false;
      for (auto& n : nodes) {
        for (auto& m : n->take_messages()) {
          if (!live[m.from] || !live[m.to]) continue;
          nodes[m.to]->receive(m);
          moved = true;
        }
      }
    }
  }
  void elect(NodeId i, const std::vector<bool>& live) {
    const auto term = nodes[i]->term();
    while (nodes[i]->term() == term) nodes[i]->tick();
    settle(live);
  }
};

std::vector<std::byte> cmd(unsigned char b) { return {std::byte{b}}; }

TEST(RaftCommit, MajorityCommitsAndFollowersLearnOnHeartbeat) {
  Pair p(3);
  std::vector<bool> all(3, true);
  p.elect(0, all);
  ASSERT_EQ(p.nodes[0]->role(), Role::Leader);
  auto index = p.nodes[0]->propose(cmd(7));
  p.settle(all);
  EXPECT_EQ(p.nodes[0]->commit_index(), *index);
  auto applied = p.nodes[0]->take_committed();
  ASSERT_EQ(applied.size(), 2u);  // the no-op, then the command
  EXPECT_TRUE(applied[0].second.command.empty());
  EXPECT_EQ(applied[1].second.command, cmd(7));
  EXPECT_TRUE(p.nodes[0]->take_committed().empty());
  // Followers learn the new commit index with the next AppendEntries.
  for (int i = 0; i < 3; ++i) p.nodes[0]->tick();
  p.settle(all);
  EXPECT_EQ(p.nodes[1]->commit_index(), *index);
  EXPECT_EQ(p.nodes[2]->take_committed().size(), 2u);
}

TEST(RaftCommit, MinorityLeaderNeverCommits) {
  Pair p(5);
  std::vector<bool> two{true, true, false, false, false};
  // Votes from nodes 2..4 are needed for the election, so allow them once.
  p.elect(0, std::vector<bool>(5, true));
  ASSERT_EQ(p.nodes[0]->role(), Role::Leader);
  const auto committed = p.nodes[0]->commit_index();
  for (unsigned char i = 0; i < 10; ++i) p.nodes[0]->propose(cmd(i));
  for (int t = 0; t < 100; ++t) {
    p.nodes[0]->tick();
    p.settle(two);
  }
  EXPECT_EQ(p.nodes[1]->log().last_index(), p.nodes[0]->log().last_index());
  EXPECT_EQ(p.nodes[0]->commit_index(), committed);
  EXPECT_EQ(p.nodes[1]->commit_index(), committed);
}

TEST(RaftCommit, OldTermEntriesNeedACurrentTermEntryAbove) {
  // Node 0 holds an uncommitted term-1 entry at index 1, then wins term 2.
  Pair p(3);
  p.storage[0]->save_vote(1, 0);
  std::vector<Entry> old{Entry{1, cmd(1)}};
  p.storage[0]->save_log(1, old);
  p.nodes[0] = std::make_unique<Node>(0, Config{}, *p.storage[0], 9);
  while (p.nodes[0]->role() != Role::Candidate) p.nodes[0]->tick();
  for (auto& m : p.nodes[0]->take_messages()) {
    if (std::holds_alternative<VoteRequest>(m.body)) p.nodes[m.to]->receive(m);
  }
  for (auto& m : p.nodes[1]->take_messages()) p.nodes[0]->receive(m);
  ASSERT_EQ(p.nodes[0]->role(), Role::Leader);
  const auto term = p.nodes[0]->term();
  (void)p.nodes[0]->take_messages();
  // A majority now stores index 1 (term 1). Raft figure 8: not committed.
  p.nodes[0]->receive(Message{1, 0, AppendReply{term, true, 1, 0}});
  EXPECT_EQ(p.nodes[0]->commit_index(), 0u);
  // Once the term-2 no-op at index 2 is on a majority, both commit.
  p.nodes[0]->receive(Message{1, 0, AppendReply{term, true, 2, 0}});
  EXPECT_EQ(p.nodes[0]->commit_index(), 2u);
}

TEST(RaftCommit, FollowerCommitIsCappedByVerifiedPrefix) {
  Pair p(2);
  // Leader says commit=5 but only proves entries up to index 1.
  p.nodes[1]->receive(Message{0, 1, AppendRequest{1, 0, 0, {Entry{1, cmd(1)}}, 5}});
  EXPECT_EQ(p.nodes[1]->commit_index(), 1u);
  // A heartbeat with an older commit never moves it back.
  p.nodes[1]->receive(Message{0, 1, AppendRequest{1, 1, 1, {}, 0}});
  EXPECT_EQ(p.nodes[1]->commit_index(), 1u);
}

TEST(RaftCommit, RestartRelearnsCommitAndReapplies) {
  Pair p(3);
  std::vector<bool> all(3, true);
  p.elect(0, all);
  p.nodes[0]->propose(cmd(1));
  p.settle(all);
  for (int i = 0; i < 3; ++i) p.nodes[0]->tick();
  p.settle(all);
  ASSERT_EQ(p.nodes[2]->commit_index(), 2u);
  p.nodes[2] = std::make_unique<Node>(2, Config{}, *p.storage[2], 77);
  EXPECT_EQ(p.nodes[2]->commit_index(), 0u);
  EXPECT_EQ(p.nodes[2]->log().last_index(), 2u);
  for (int i = 0; i < 3; ++i) p.nodes[0]->tick();
  p.settle(all);
  EXPECT_EQ(p.nodes[2]->take_committed().size(), 2u);
}
}  // namespace
}  // namespace ome::raft
