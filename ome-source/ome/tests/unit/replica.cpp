#include "ome/replica/replica.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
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

TEST(Replica, StaysValidWhenMoved) {
  Replica first;
  ASSERT_EQ(first.apply(1, limit(1, 1, Side::Buy, 100, 5)), Replica::Result::Applied);
  Replica moved = std::move(first);  // The engine must still reach its sink.
  EXPECT_EQ(moved.apply(2, limit(2, 1, Side::Sell, 100, 2)), Replica::Result::Applied);
  EXPECT_EQ(moved.state().orders.front().shown, 3U);
  Primary primary;
  primary.submit(limit(1, 1, Side::Buy, 100, 5));
  Primary other = std::move(primary);
  other.submit(CancelOrder{1, 1, 1});
  EXPECT_EQ(other.sequence(), 2U);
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

// A link that loses, repeats and reorders frames. Each tick it delivers
// at most one frame from a small in-flight window, chosen at random.
class LossyLink {
 public:
  LossyLink(std::uint64_t seed, unsigned drop, unsigned duplicate)
      : rng_(seed), drop_(drop), duplicate_(duplicate) {}
  void send(const Bytes& frame) {
    if (rng_() % 100 < drop_) return;
    in_flight_.push_back(frame);
    if (rng_() % 100 < duplicate_) in_flight_.push_back(frame);
  }
  std::optional<Bytes> receive() {
    if (in_flight_.empty()) return std::nullopt;
    const auto i = rng_() % std::min<std::size_t>(in_flight_.size(), 4);
    auto frame = in_flight_[i];
    in_flight_.erase(in_flight_.begin() + static_cast<std::ptrdiff_t>(i));
    return frame;
  }
  [[nodiscard]] bool idle() const { return in_flight_.empty(); }

 private:
  std::mt19937_64 rng_;
  unsigned drop_, duplicate_;
  std::vector<Bytes> in_flight_;
};

// Replication must not rely on the transport: frames that arrive after a gap
// are refused, the replica asks for a resend from applied() + 1, and repeats
// are ignored. Both replicas still match the primary at every checkpoint.
TEST(Primary, ReplicasConvergeOverALinkThatDropsDuplicatesAndReorders) {
  std::mt19937_64 rng(4444);
  Primary primary(mixed());
  struct Follower {
    Replica replica;
    LossyLink link;
    std::uint64_t gaps = 0, duplicates = 0, resends = 0;
  };
  std::vector<std::unique_ptr<Follower>> followers;
  followers.push_back(std::make_unique<Follower>(Follower{Replica(mixed()), {1, 10, 10}}));
  followers.push_back(std::make_unique<Follower>(Follower{Replica(mixed()), {2, 30, 20}}));
  std::map<std::uint64_t, std::uint64_t> recorded;
  std::size_t compared = 0;
  auto deliver = [&](Follower& f) {
    while (auto frame = f.link.receive()) {
      const auto result = f.replica.apply(*frame);
      f.gaps += result == Replica::Result::Gap;
      f.duplicates += result == Replica::Result::Duplicate;
      if (result != Replica::Result::Applied) continue;
      if (auto it = recorded.find(f.replica.applied()); it != recorded.end()) {
        ASSERT_EQ(f.replica.checksum(), it->second) << "at " << f.replica.applied();
        ++compared;
      }
    }
    // Nothing left in flight but the replica is behind: ask for a resend of
    // at most one window, as a real retransmission request would.
    if (f.replica.applied() < primary.sequence()) {
      ++f.resends;
      const auto missing = primary.since(f.replica.applied() + 1);
      for (const auto& frame : missing.first(std::min<std::size_t>(missing.size(), 64)))
        f.link.send(frame);
    }
  };
  for (int i = 0; i < 30000; ++i) {
    const auto before = primary.sequence();
    primary.submit(random_request(rng));
    if (primary.sequence() == before) continue;
    if (primary.sequence() % 25 == 0) recorded[primary.sequence()] = primary.checksum();
    for (auto& f : followers) {
      f->link.send(primary.since(primary.sequence()).front());
      if (rng() % 8 == 0) deliver(*f);
    }
  }
  for (auto& f : followers) {
    for (int round = 0; f->replica.applied() < primary.sequence(); ++round) {
      ASSERT_LT(round, 10000) << "replica never caught up";
      deliver(*f);
    }
    EXPECT_EQ(f->replica.checksum(), primary.checksum());
    EXPECT_GT(f->gaps, 100U);  // The faults really happened.
    EXPECT_GT(f->duplicates, 100U);
    EXPECT_GT(f->resends, 10U);
  }
  EXPECT_GT(compared, recorded.size());  // Most checkpoints seen by both.
}

class ReplicaRestart : public testing::Test {
 protected:
  void SetUp() override {
    auto pattern = (std::filesystem::temp_directory_path() / "replica.XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    dir = pattern;
  }
  void TearDown() override { std::filesystem::remove_all(dir); }
  std::filesystem::path dir;
};

// P44 done-when: a restarted replica loads its snapshot, replays the missing
// suffix and reaches the primary's state at a common sequence number.
TEST_F(ReplicaRestart, SnapshotPlusSuffixReachesThePrimaryState) {
  std::mt19937_64 rng(4401);
  Primary primary(mixed());
  Replica survivor(mixed());
  std::map<std::uint64_t, std::uint64_t> recorded;
  auto drive = [&](int requests) {
    for (int i = 0; i < requests; ++i) {
      const auto before = primary.sequence();
      primary.submit(random_request(rng));
      if (primary.sequence() != before && primary.sequence() % 10 == 0)
        recorded[primary.sequence()] = primary.checksum();
    }
    catch_up(survivor, primary.since(survivor.applied() + 1));
  };
  const auto snapshot = dir / "replica.snapshot";
  std::uint64_t saved = 0, primary_at_save = 0;
  {
    Replica doomed(mixed());
    drive(8000);
    catch_up(doomed, primary.since(1));
    doomed.save(snapshot);
    saved = doomed.applied();
    ASSERT_EQ(saved, primary.sequence());
    primary_at_save = primary.checksum();
    drive(2000);  // Commands it never saw before being killed.
    catch_up(doomed, primary.since(doomed.applied() + 1).first(17));
  }  // Killed with 17 unsnapshotted commands: they are lost with it.
  drive(4000);

  Replica restarted(mixed());
  ASSERT_TRUE(restarted.load(snapshot));
  EXPECT_EQ(restarted.applied(), saved);
  EXPECT_EQ(restarted.checksum(), primary_at_save);  // The common sequence.
  std::size_t compared = 0;
  for (const auto& frame : primary.since(restarted.applied() + 1)) {
    ASSERT_EQ(restarted.apply(frame), Replica::Result::Applied);
    if (auto it = recorded.find(restarted.applied()); it != recorded.end()) {
      ASSERT_EQ(restarted.checksum(), it->second) << "at " << restarted.applied();
      ++compared;
    }
  }
  EXPECT_GT(compared, 100U);
  EXPECT_EQ(restarted.applied(), primary.sequence());
  EXPECT_EQ(restarted.checksum(), primary.checksum());
  EXPECT_EQ(restarted.checksum(), survivor.checksum());
}

TEST_F(ReplicaRestart, MissingAndCorruptSnapshots) {
  Replica fresh;
  EXPECT_FALSE(fresh.load(dir / "none"));
  Replica writer;
  ASSERT_EQ(writer.apply(1, limit(1, 1, Side::Buy, 100, 5)), Replica::Result::Applied);
  writer.save(dir / "good");
  EXPECT_THROW(writer.load(dir / "good"), std::logic_error);  // Not fresh.
  {
    std::fstream f(dir / "good", std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(-3, std::ios::end);
    f.put('\x7f');
  }
  Replica reader;
  EXPECT_THROW(reader.load(dir / "good"), std::runtime_error);
}
}  // namespace
}  // namespace ome::replica
