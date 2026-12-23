#include <gtest/gtest.h>

#include "ome/md/publisher.hpp"
#include "ome/md/subscriber.hpp"

namespace ome::md {
namespace {
// Serves recovery straight from the publisher, as the TCP service does.
struct LocalRecovery : RecoverySource {
  Publisher* publisher = nullptr;
  int requests = 0;
  std::vector<Buffer> request(const RecoveryRequest& r) override {
    ++requests;
    if (r.kind == RecoveryRequest::Kind::Snapshot) return publisher->snapshot();
    return publisher->retransmit(r.from, r.count);
  }
};

// One message per packet, captured so the test chooses the delivery order.
struct Feed : testing::Test {
  std::vector<Buffer> sent;
  Publisher publisher{
      7, [this](std::span<const std::byte> b) { sent.emplace_back(b.begin(), b.end()); }, 64};
  LocalRecovery recovery;
  void SetUp() override { recovery.publisher = &publisher; }
  void level(Price price, std::uint64_t total, Side side = Side::Buy) {
    publisher.publish(LevelUpdate{1, side, price, total});
    publisher.flush();
  }
};

TEST_F(Feed, PublisherSequencesAndBatches) {
  publisher.publish(LevelUpdate{1, Side::Buy, 100, 5});
  publisher.publish(Trade{1, 100, 2, 1, 2});
  publisher.publish(LevelUpdate{1, Side::Buy, 100, 3});
  publisher.flush();
  publisher.flush();  // Nothing pending: no packet.
  publisher.heartbeat();
  ASSERT_EQ(sent.size(), 2u);
  auto data = decode(sent[0]);
  ASSERT_TRUE(data);
  EXPECT_EQ(data->header.seq, 1u);
  EXPECT_EQ(data->header.count, 3);
  EXPECT_EQ(data->header.session, 7u);
  auto beat = decode(sent[1]);
  ASSERT_TRUE(beat && beat->heartbeat());
  EXPECT_EQ(beat->header.seq, 4u);
  EXPECT_EQ(publisher.last_seq(), 3u);
  EXPECT_EQ(publisher.book().at(1, Side::Buy, 100), 3u);
}

TEST_F(Feed, PublisherSplitsAtMtu) {
  for (Price p = 1; p <= 200; ++p) publisher.publish(LevelUpdate{1, Side::Sell, p, 1});
  publisher.flush();
  std::uint64_t next = 1;
  for (const auto& bytes : sent) {
    EXPECT_LE(bytes.size(), kDefaultMtu);
    auto packet = decode(bytes);
    ASSERT_TRUE(packet);
    EXPECT_EQ(packet->header.seq, next);
    next += packet->header.count;
  }
  EXPECT_EQ(next, 201u);
  EXPECT_EQ(sent.size(), 4u);  // 57 updates of 24 bytes fit in 1400.
}

TEST_F(Feed, InOrderStreamIsCurrent) {
  Subscriber sub(&recovery);
  level(100, 5);
  level(101, 6, Side::Sell);
  level(100, 0);
  // A fresh publisher's first packet has sequence 1, yet the subscriber still
  // joins through a snapshot: it cannot know nothing came before.
  for (auto& b : sent) sub.on_packet(b);
  EXPECT_FALSE(sub.stale());
  EXPECT_EQ(sub.book(), publisher.book());
  EXPECT_EQ(sub.expected(), 4u);
  EXPECT_EQ(sub.health().gaps, 0u);
  EXPECT_EQ(sub.health().snapshots, 1u);
}

struct Joined : Feed {
  Subscriber sub{&recovery};
  void SetUp() override {
    Feed::SetUp();
    level(100, 1);
    sub.on_packet(sent.back());  // Join: one snapshot, then in sync.
    ASSERT_FALSE(sub.stale());
    sent.clear();
  }
  const Health& health() const { return sub.health(); }
};

TEST_F(Joined, DropIsDetectedAndRetransmitted) {
  for (Price p = 101; p <= 104; ++p) level(p, 1);
  sub.on_packet(sent[0]);
  sub.on_packet(sent[2]);  // sent[1] lost
  EXPECT_TRUE(sub.stale());
  EXPECT_EQ(health().gaps, 1u);
  EXPECT_EQ(health().buffered, 1u);
  EXPECT_NE(sub.book(), publisher.book());
  sub.poll();
  EXPECT_FALSE(sub.stale());
  EXPECT_EQ(health().retransmit_requests, 1u);
  EXPECT_EQ(health().retransmitted, 1u);
  sub.on_packet(sent[3]);
  EXPECT_EQ(sub.book(), publisher.book());
}

TEST_F(Joined, DuplicatesAreCountedAndIgnored) {
  level(101, 1);
  level(101, 2);
  sub.on_packet(sent[0]);
  sub.on_packet(sent[1]);
  sub.on_packet(sent[0]);
  sub.on_packet(sent[1]);
  EXPECT_EQ(health().duplicates, 2u);
  EXPECT_EQ(health().gaps, 0u);
  EXPECT_EQ(sub.book().at(1, Side::Buy, 101), 2u);  // The older total did not come back.
  EXPECT_FALSE(sub.stale());
}

TEST_F(Joined, ReorderWithinWindowNeedsNoRecovery) {
  for (Price p = 101; p <= 106; ++p) level(p, 1);
  for (int i : {0, 2, 3, 1, 5, 4}) sub.on_packet(sent[i]);
  EXPECT_FALSE(sub.stale());
  EXPECT_EQ(health().gaps, 2u);
  EXPECT_EQ(health().reordered, 2u);
  EXPECT_EQ(health().retransmit_requests, 0u);
  EXPECT_EQ(sub.book(), publisher.book());
}

TEST_F(Joined, DuplicateOfBufferedPacketIsNotReorder) {
  for (Price p = 101; p <= 103; ++p) level(p, 1);
  for (int i : {0, 2, 2, 1}) sub.on_packet(sent[i]);
  EXPECT_EQ(health().duplicates, 1u);
  EXPECT_EQ(health().reordered, 1u);
  EXPECT_EQ(sub.book(), publisher.book());
}

TEST_F(Joined, GapOlderThanWindowTriggersRecovery) {
  for (Price p = 101; p <= 112; ++p) level(p, 1);
  sub.on_packet(sent[0]);
  for (std::size_t i = 2; i < sent.size(); ++i) sub.on_packet(sent[i]);  // sent[1] lost
  EXPECT_FALSE(sub.stale());
  EXPECT_EQ(health().retransmit_requests, 1u);
  EXPECT_EQ(sub.book(), publisher.book());
  sub.on_packet(sent[1]);  // Arrives after recovery: a duplicate now.
  EXPECT_EQ(health().duplicates, 1u);
}

TEST_F(Joined, LostTailIsFoundByHeartbeat) {
  level(101, 1);
  level(102, 1);
  publisher.heartbeat();
  sub.on_packet(sent[0]);
  sub.on_packet(sent[2]);  // Heartbeat says sequence 4 is next.
  EXPECT_TRUE(sub.stale());
  EXPECT_EQ(health().gaps, 1u);
  sub.poll();
  EXPECT_FALSE(sub.stale());
  EXPECT_EQ(sub.book(), publisher.book());
}

TEST_F(Joined, ExpiredHistoryFallsBackToSnapshot) {
  for (int i = 0; i < 100; ++i) level(200 + i % 7, i % 5);  // History holds 64.
  sub.on_packet(sent.back());
  EXPECT_TRUE(sub.stale());
  sub.poll();
  EXPECT_FALSE(sub.stale());
  EXPECT_EQ(health().snapshots, 2u);  // The join plus this one.
  EXPECT_EQ(sub.book(), publisher.book());
  EXPECT_EQ(sub.expected(), publisher.last_seq() + 1);
}

TEST_F(Feed, BoundedReorderBufferForcesRecovery) {
  Subscriber sub(&recovery, {.reorder_capacity = 4, .reorder_window = 1000});
  level(1, 1);
  sub.on_packet(sent[0]);
  for (Price p = 2; p <= 40; ++p) level(p, 1);
  for (std::size_t i = 2; i < sent.size(); ++i) sub.on_packet(sent[i]);
  EXPECT_LE(sub.health().buffered_peak, 4u);
  EXPECT_GE(sub.health().overflows, 1u);
  EXPECT_FALSE(sub.stale());
  EXPECT_EQ(sub.book(), publisher.book());
}

TEST_F(Feed, IgnoresMalformedForeignAndInjectedSnapshots) {
  Subscriber sub(&recovery);
  level(1, 1);
  sub.on_packet(sent[0]);
  Buffer junk(5, std::byte{1});
  sub.on_packet(junk);
  const std::vector<Message> stray{LevelUpdate{1, Side::Buy, 9, 9}};
  sub.on_packet(encode({kVersion, 0, 1, 99, 2}, stray));
  sub.on_packet(publisher.snapshot()[0]);
  EXPECT_EQ(sub.health().malformed, 2u);
  EXPECT_EQ(sub.health().foreign, 1u);
  EXPECT_EQ(sub.book(), publisher.book());
  EXPECT_FALSE(sub.stale());
}

TEST_F(Feed, WithoutRecoveryStaysStale) {
  Subscriber sub;
  level(1, 1);
  sub.on_packet(sent[0]);
  EXPECT_TRUE(sub.stale());
  EXPECT_FALSE(sub.synced());
}

TEST_F(Feed, SnapshotSpansPacketsAndTracksTrades) {
  for (Price p = 1; p <= 150; ++p)
    publisher.publish(LevelUpdate{2, Side::Buy, p, static_cast<std::uint64_t>(p)});
  publisher.publish(Trade{2, 150, 1, 10, 11});
  publisher.flush();
  auto snap = publisher.snapshot();
  EXPECT_EQ(snap.size(), 3u);
  for (std::size_t i = 0; i < snap.size(); ++i) {
    auto packet = decode(snap[i]);
    ASSERT_TRUE(packet);
    EXPECT_EQ(packet->header.seq, 151u);
    EXPECT_EQ(static_cast<bool>(packet->header.flags & kLastSnapshot), i + 1 == snap.size());
  }
  Subscriber sub(&recovery);
  sub.poll();
  EXPECT_EQ(sub.book(), publisher.book());
  EXPECT_EQ(sub.book().top(2).bid, 150);
  EXPECT_EQ(sub.book().top(2).ask, 0);
  publisher.publish(Trade{2, 150, 4, 12, 13});
  publisher.flush();
  sub.on_packet(sent.back());
  EXPECT_EQ(sub.health().trades, 1u);
  EXPECT_EQ(sub.last_trades().at(1).qty, 4u);
}

TEST(MdBook, TopAndDigest) {
  LevelBook a, b;
  a.apply({1, Side::Buy, 99, 5});
  a.apply({1, Side::Buy, 100, 2});
  a.apply({1, Side::Sell, 102, 4});
  a.apply({1, Side::Sell, 101, 1});
  a.apply({2, Side::Buy, 500, 1});
  auto top = a.top(1);
  EXPECT_EQ(top.bid, 100);
  EXPECT_EQ(top.bid_size, 2u);
  EXPECT_EQ(top.ask, 101);
  EXPECT_EQ(top.ask_size, 1u);
  EXPECT_EQ(a.top(3).bid, 0);
  for (auto l : a.levels()) b.apply(l);
  EXPECT_EQ(a.digest(), b.digest());
  b.apply({1, Side::Sell, 101, 0});
  EXPECT_NE(a.digest(), b.digest());
  EXPECT_EQ(b.size(), 4u);
}
}  // namespace
}  // namespace ome::md
