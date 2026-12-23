#include "ome/replica/replica.hpp"

#include <gtest/gtest.h>

#include <map>
#include <random>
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

// Random traffic over 4 symbols and 64 IDs: limits (some icebergs), market
// and IOC orders, cancels and modifies. Many are rejected; only accepted ones
// reach the replicas.
Request random_request(std::mt19937_64& rng) {
  const OrderId id = 1 + rng() % 64;
  const Symbol symbol = 1 + rng() % 4;
  const Account account = rng() % 3;
  const Price price = 990 + static_cast<Price>(rng() % 21);
  const Quantity qty = 1 + rng() % 20;
  switch (rng() % 10) {
    case 0:
    case 1:
      return CancelOrder{id, symbol, account};
    case 2:
      return ModifyOrder{id, symbol, price, qty, account};
    case 3:
      return NewOrder{id, symbol, rng() % 2 ? Side::Buy : Side::Sell, OrderType::Market,
                      TimeInForce::IOC, 0, qty, account};
    default: {
      NewOrder n = limit(id, symbol, rng() % 2 ? Side::Buy : Side::Sell, price, qty, account);
      if (rng() % 4 == 0) n.display = 1 + qty / 4;
      if (rng() % 8 == 0) n.tif = TimeInForce::IOC;
      return n;
    }
  }
}

Allocations mixed() {
  Allocations policies{};
  policies[1] = {Allocation::Kind::ProRata, 0};
  policies[2] = {Allocation::Kind::Split, 40};
  return policies;
}

TEST(Primary, SequencesOnlyAcceptedCommands) {
  Primary primary;
  EXPECT_FALSE(primary.submit(limit(1, 1, Side::Buy, 100, 5)).empty());
  primary.submit(limit(1, 1, Side::Buy, 100, 5));  // Duplicate ID: rejected.
  primary.submit(CancelOrder{1, 1, 1});
  ASSERT_EQ(primary.sequence(), 2U);
  const auto frames = primary.since(1);
  EXPECT_EQ(decode(frames[0])->seq, 1U);
  EXPECT_EQ(decode(frames[1])->message, (Message{CancelOrder{1, 1, 1}}));
  EXPECT_EQ(primary.since(2).size(), 1U);
  EXPECT_TRUE(primary.since(3).empty());
  EXPECT_TRUE(primary.since(99).empty());
}

// The P44 baseline: a primary and two replicas, one following every command
// and one catching up in bursts, agree on the P45 checksum at every
// sequence number where the primary recorded one.
TEST(Primary, TwoReplicasMatchThePrimaryAtEveryCommonSequence) {
  std::mt19937_64 rng(44);
  Primary primary(mixed());
  Replica live(mixed()), bursty(mixed());
  std::map<std::uint64_t, std::uint64_t> recorded;  // seq -> primary checksum
  std::size_t compared = 0;
  auto check = [&](const Replica& r) {
    if (auto it = recorded.find(r.applied()); it != recorded.end()) {
      ASSERT_EQ(r.checksum(), it->second) << "at sequence " << r.applied();
      ++compared;
    }
  };
  for (int i = 0; i < 40000; ++i) {
    const auto before = primary.sequence();
    primary.submit(random_request(rng));
    if (primary.sequence() == before) continue;
    if (primary.sequence() % 50 == 0) recorded[primary.sequence()] = primary.checksum();
    ASSERT_EQ(catch_up(live, primary.since(live.applied() + 1)), 1U);
    check(live);
    if (rng() % 97 == 0) {
      for (const auto& frame : primary.since(bursty.applied() + 1)) {
        ASSERT_EQ(bursty.apply(frame), Replica::Result::Applied);
        check(bursty);
      }
    }
  }
  for (const auto& frame : primary.since(bursty.applied() + 1)) {
    ASSERT_EQ(bursty.apply(frame), Replica::Result::Applied);
    check(bursty);
  }
  EXPECT_EQ(live.applied(), primary.sequence());
  EXPECT_EQ(bursty.applied(), primary.sequence());
  EXPECT_EQ(live.checksum(), primary.checksum());
  EXPECT_EQ(bursty.checksum(), primary.checksum());
  EXPECT_GT(primary.sequence(), 5000U);
  EXPECT_EQ(compared, 2 * recorded.size());
}
}  // namespace
}  // namespace ome::replica
