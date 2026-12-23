#include "ome/replica/replica.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace ome::replica {
namespace {
NewOrder limit(OrderId id, Symbol symbol, Side side, Price price, Quantity qty,
               Account account = 1) {
  return {id, symbol, side, OrderType::Limit, TimeInForce::GTC, price, qty, account};
}

TEST(Replica, AppliesCommandsInSequenceOrder) {
  Replica replica;
  EXPECT_EQ(replica.applied(), 0U);
  EXPECT_EQ(replica.apply(1, limit(1, 1, Side::Buy, 100, 5)), Replica::Result::Applied);
  EXPECT_EQ(replica.apply(2, limit(2, 1, Side::Sell, 100, 3)), Replica::Result::Applied);
  EXPECT_EQ(replica.applied(), 2U);
  const auto state = replica.state();
  ASSERT_EQ(state.orders.size(), 1U);
  EXPECT_EQ(state.orders[0].shown, 2U);
  EXPECT_TRUE(std::holds_alternative<Accepted>(replica.events().front()));
}

TEST(Replica, IgnoresDuplicatesAndRefusesGaps) {
  Replica replica;
  ASSERT_EQ(replica.apply(1, limit(1, 1, Side::Buy, 100, 5)), Replica::Result::Applied);
  const auto before = replica.checksum();
  // A redelivered command must not be applied twice, even if its content
  // differs: the sequence alone decides.
  EXPECT_EQ(replica.apply(1, limit(9, 2, Side::Buy, 50, 1)), Replica::Result::Duplicate);
  EXPECT_EQ(replica.apply(3, limit(3, 1, Side::Buy, 99, 5)), Replica::Result::Gap);
  EXPECT_EQ(replica.applied(), 1U);
  EXPECT_EQ(replica.checksum(), before);
}

TEST(Replica, ARejectedReplicatedCommandIsDivergence) {
  Replica replica;
  ASSERT_EQ(replica.apply(1, limit(1, 1, Side::Buy, 100, 5)), Replica::Result::Applied);
  // The primary would have rejected this duplicate ID, so never sent it.
  EXPECT_THROW(replica.apply(2, limit(1, 1, Side::Buy, 100, 5)), Divergence);
  EXPECT_THROW(replica.apply(2, CancelOrder{77, 1, 1}), Divergence);
  EXPECT_EQ(replica.applied(), 1U);
}

TEST(Replica, AppliesJournalFramesAndRejectsGarbage) {
  Replica replica;
  EXPECT_EQ(replica.apply(encode(frame_of(1, Request{limit(1, 3, Side::Sell, 10, 1)}))),
            Replica::Result::Applied);
  Bytes garbage{};
  EXPECT_THROW(replica.apply(garbage), Divergence);
  // A response frame is not a command.
  EXPECT_THROW(replica.apply(encode({2, Heartbeat{}})), Divergence);
}

TEST(Replica, UsesItsAllocationPolicies) {
  Allocations policies{};
  policies[0] = {Allocation::Kind::ProRata, 0};
  Replica fifo, prorata(policies);
  for (auto* r : {&fifo, &prorata}) {
    ASSERT_EQ(r->apply(1, limit(1, 1, Side::Buy, 100, 6)), Replica::Result::Applied);
    ASSERT_EQ(r->apply(2, limit(2, 1, Side::Buy, 100, 4)), Replica::Result::Applied);
    ASSERT_EQ(r->apply(3, limit(3, 1, Side::Sell, 100, 5, 2)), Replica::Result::Applied);
  }
  EXPECT_NE(fifo.checksum(), prorata.checksum());
  EXPECT_EQ(prorata.state().orders[0].shown, 3U);  // Pro-rata: 6 - 3.
  EXPECT_EQ(fifo.state().orders.size(), 2U);       // FIFO: 1 has 1 left, 2 untouched.
}
}  // namespace
}  // namespace ome::replica
