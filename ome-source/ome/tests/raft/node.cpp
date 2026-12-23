#include <gtest/gtest.h>

#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

#include "ome/raft/node.hpp"

namespace ome::raft {
namespace {

// Hand-driven cluster: messages wait in one FIFO queue until delivered, and a
// filter can drop them. No randomness beyond each node's own timer seed.
struct Bench {
  explicit Bench(std::size_t n, Config config = {}) {
    config.cluster_size = n;
    for (NodeId i = 0; i < n; ++i) {
      storage.push_back(std::make_unique<MemoryStorage>());
      nodes.push_back(std::make_unique<Node>(i, config, *storage.back(), 100 + i));
    }
  }
  Node& operator[](NodeId i) { return *nodes[i]; }
  void collect() {
    for (auto& n : nodes)
      for (auto& m : n->take_messages()) queue.push_back(std::move(m));
  }
  // Delivers until no message is left. Returns the number delivered.
  std::size_t settle() {
    std::size_t delivered = 0;
    collect();
    while (!queue.empty()) {
      auto m = std::move(queue.front());
      queue.pop_front();
      if (!filter || filter(m)) {
        nodes[m.to]->receive(m);
        ++delivered;
      }
      collect();
    }
    return delivered;
  }
  // Ticks only node 'i' until it starts an election.
  void timeout(NodeId i) {
    const auto term = nodes[i]->term();
    while (nodes[i]->term() == term) nodes[i]->tick();
  }
  std::vector<std::unique_ptr<MemoryStorage>> storage;
  std::vector<std::unique_ptr<Node>> nodes;
  std::deque<Message> queue;
  std::function<bool(const Message&)> filter;
};

TEST(RaftElection, SingleNodeElectsItself) {
  Bench b(1);
  b.timeout(0);
  EXPECT_EQ(b[0].role(), Role::Leader);
  EXPECT_EQ(b[0].term(), 1u);
  EXPECT_EQ(b.storage[0]->load().voted_for, 0u);
}

TEST(RaftElection, TimeoutWinsMajorityAndOthersFollow) {
  Bench b(3);
  b.timeout(1);
  EXPECT_EQ(b[1].role(), Role::Candidate);
  b.settle();
  EXPECT_EQ(b[1].role(), Role::Leader);
  for (NodeId i : {0u, 2u}) {
    EXPECT_EQ(b[i].role(), Role::Follower);
    EXPECT_EQ(b[i].term(), 1u);
    EXPECT_EQ(b[i].voted_for(), 1u);
    EXPECT_EQ(b[i].leader(), 1u);
  }
}

TEST(RaftElection, OneVotePerTermEvenWhenDuplicated) {
  Bench b(3);
  b.timeout(0);
  b.timeout(1);  // both are candidates in term 1 and voted for themselves
  b.collect();
  // Deliver every request twice; nobody may grant a second candidate.
  std::deque<Message> twice;
  for (auto& m : b.queue) {
    twice.push_back(m);
    twice.push_back(m);
  }
  b.queue = twice;
  b.settle();
  int leaders = 0;
  for (auto& n : b.nodes) leaders += n->role() == Role::Leader;
  EXPECT_EQ(leaders, 1);  // node 2 voted for whichever request reached it first
  EXPECT_EQ(b[2].voted_for(), 0u);
}

TEST(RaftElection, MinorityCandidateCannotWin) {
  Bench b(5);
  b.filter = [](const Message& m) { return m.from <= 1 && m.to <= 1; };
  for (int round = 0; round < 5; ++round) {
    b.timeout(0);
    b.settle();
    EXPECT_NE(b[0].role(), Role::Leader);
  }
  EXPECT_EQ(b[0].term(), 5u);
}

TEST(RaftElection, HigherTermDemotesLeaderAndClearsVote) {
  Bench b(3);
  b.timeout(0);
  b.settle();
  ASSERT_EQ(b[0].role(), Role::Leader);
  b[0].receive(Message{2, 0, VoteRequest{7, 0, 0}});
  EXPECT_EQ(b[0].role(), Role::Follower);
  EXPECT_EQ(b[0].term(), 7u);
  // Same log, so the vote is granted in the new term and persisted.
  EXPECT_EQ(b[0].voted_for(), 2u);
  EXPECT_EQ(b.storage[0]->load().term, 7u);
}

TEST(RaftElection, StaleTermMessagesAreRejected) {
  Bench b(3);
  b.timeout(0);
  b.settle();
  b.timeout(1);
  b.settle();
  ASSERT_EQ(b[1].role(), Role::Leader);
  ASSERT_EQ(b[1].term(), 2u);
  b[1].receive(Message{0, 1, AppendRequest{1, 0, 0, {}, 0}});
  auto out = b[1].take_messages();
  ASSERT_EQ(out.size(), 1u);
  auto reply = std::get<AppendReply>(out[0].body);
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.term, 2u);
  EXPECT_EQ(b[1].role(), Role::Leader);
}

TEST(RaftElection, VoteSurvivesRestart) {
  Bench b(3);
  b.timeout(0);
  b.settle();
  // Node 2 restarts from its storage and still refuses a rival in term 1.
  Node restarted(2, Config{}, *b.storage[2], 7);
  EXPECT_EQ(restarted.term(), 1u);
  EXPECT_EQ(restarted.voted_for(), 0u);
  restarted.receive(Message{1, 2, VoteRequest{1, 0, 0}});
  auto out = restarted.take_messages();
  ASSERT_EQ(out.size(), 1u);
  EXPECT_FALSE(std::get<VoteReply>(out[0].body).granted);
}

TEST(RaftElection, InvalidConfigIsRejected) {
  MemoryStorage s;
  EXPECT_THROW(Node(3, Config{}, s, 1), std::invalid_argument);
  EXPECT_THROW(Node(0, Config{3, 10, 5, 3}, s, 1), std::invalid_argument);
  EXPECT_THROW(Node(0, Config{3, 10, 20, 10}, s, 1), std::invalid_argument);
}
}  // namespace
}  // namespace ome::raft
