// Raft log entries carrying encoded order requests, applied by every node to
// its own matching engine. Committed prefixes are identical, so the books are.
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/protocol/codec.hpp"
#include "ome/raft/checker.hpp"
#include "ome/raft/sim.hpp"

namespace ome::raft {
namespace {
using Engine = MatchingEngine<RecordingSink>;

struct Replica {
  RecordingSink sink;
  std::unique_ptr<Engine> engine = std::make_unique<Engine>(sink, 4096);
  std::uint64_t fills = 0;
  void apply(const Entry& e) {
    if (e.command.empty()) return;  // leader no-op
    auto frame = decode(e.command);
    ASSERT_TRUE(frame);
    auto request = request_of(*frame);
    ASSERT_TRUE(request);
    engine->process(*request);
    for (auto& ev : sink.events) fills += std::holds_alternative<Fill>(ev);
    sink.events.clear();
  }
  void reset() {
    engine = std::make_unique<Engine>(sink, 4096);
    fills = 0;
  }
};

std::vector<std::byte> order(Rng& rng, std::uint64_t seq) {
  Request r;
  if (seq > 10 && rng.next() % 4 == 0) {
    r = CancelOrder{rng.between(1, seq - 1), 1, 7};
  } else {
    r = NewOrder{seq,
                 1,
                 rng.next() % 2 ? Side::Buy : Side::Sell,
                 OrderType::Limit,
                 TimeInForce::GTC,
                 static_cast<Price>(rng.between(995, 1005)),
                 static_cast<Quantity>(rng.between(1, 20)),
                 7};
  }
  auto bytes = encode(frame_of(seq, r));
  return {bytes.begin(), bytes.end()};
}

TEST(RaftEngine, ReplicasBuildIdenticalBooksThroughFaults) {
  Cluster c(5, 77, {}, {1, 4, 80, 30});
  std::vector<Replica> replicas(5);
  Replica reference;  // fed the committed sequence directly
  c.on_apply = [&](NodeId id, Index, const Entry& e) { replicas[id].apply(e); };
  c.on_restart = [&](NodeId id) { replicas[id].reset(); };
  SafetyChecker checker(5);
  attach(c, checker);
  Rng rng(5);
  std::uint64_t seq = 1;
  for (std::uint64_t t = 0; t < 3000; ++t) {
    if (t % 2 == 0 && c.propose(order(rng, seq))) ++seq;
    if (t == 900) c.crash(2);
    if (t == 1400) c.partition({{0, 4}});
    if (t == 2000) {
      c.heal();
      c.restart(2);
    }
    c.step();
  }
  c.set_net({});
  ASSERT_TRUE(c.run_until(
      [&] {
        auto lead = c.leader();
        if (!lead) return false;
        for (NodeId i = 0; i < 5; ++i)
          if (c.node(i).applied_index() != c.node(*lead).log().last_index()) return false;
        return true;
      },
      1000));
  ASSERT_TRUE(checker.ok()) << checker.violation();
  for (Index i = 1; i <= checker.committed(); ++i) reference.apply(checker.committed_entry(i));
  const auto expected = reference.engine->snapshot();
  EXPECT_GT(reference.fills, 100u);
  EXPECT_FALSE(expected.empty());
  for (auto& r : replicas) {
    EXPECT_EQ(r.engine->snapshot(), expected);
    EXPECT_EQ(r.fills, reference.fills);
    EXPECT_TRUE(r.engine->valid());
  }
}
}  // namespace
}  // namespace ome::raft
