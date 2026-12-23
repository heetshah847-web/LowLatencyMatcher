#include <gtest/gtest.h>

#include "ome/core/matching_engine.hpp"
#include "ome/recon/subscriber.hpp"
#include "ome/sim/generator.hpp"

namespace ome::recon {
namespace {

// Engine + publisher driven by a simulator scenario in closed loop.
struct Market {
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine;
  Publisher publisher;
  sim::Generator generator;
  std::uint64_t filled = 0;
  static sim::Scenario three_symbols(sim::Scenario s) {
    s.symbols = 3;
    return s;
  }
  Market(const sim::Scenario& s, std::uint64_t seed)
      : engine(sink, std::size_t{s.max_live} + 1), generator(three_symbols(s), seed) {}
  // One request; its public messages are appended to `feed`.
  void step(std::vector<Message>& feed) {
    sink.events.clear();
    engine.process(generator.next().request);
    for (const auto& e : sink.events) {
      generator.observe(e);
      publisher.publish(e, feed);
      if (const auto* f = std::get_if<Fill>(&e)) filled += f->qty;
    }
  }
};

TEST(MdSubscriber, InOrderFeedRebuildsTheVisibleBookExactly) {
  for (auto s : sim::kPresets) {
    s.max_live = 3'000;
    Market market(s, 17);
    Subscriber sub;
    std::vector<Message> feed;
    for (int i = 1; i <= 30'000; ++i) {
      feed.clear();
      market.step(feed);
      for (const auto& m : feed) sub.on(m);
      ASSERT_TRUE(sub.live()) << s.name << " request " << i;
      if (i % 500 == 0) {
        ASSERT_EQ(sub.depth(), visible_depth(market.engine)) << s.name;
      }
    }
    std::uint64_t volume = 0;
    for (Symbol sym = 1; sym <= 3; ++sym) volume += sub.volume(sym);
    EXPECT_EQ(volume, market.filled) << s.name;
    EXPECT_EQ(sub.last_seq(), market.publisher.seq());
    EXPECT_EQ(sub.counters().integrity, 0u);
  }
}

TEST(MdSubscriber, AGapMakesTheBookStale) {
  Subscriber sub;
  sub.on({1, LevelUpdate{1, Side::Buy, 100, 5, 100, 5}});
  sub.on({3, LevelUpdate{1, Side::Buy, 101, 5, 101, 5}});
  EXPECT_EQ(sub.state(), Subscriber::State::Stale);
  EXPECT_EQ(sub.counters().gaps, 1u);
  EXPECT_EQ(sub.last_seq(), 1u);
}

// A corrupted quantity produces no gap, but the next update's stated best
// disagrees with the subscriber's own book.
TEST(MdSubscriber, AnInconsistentUpdateIsCaughtByTheBestPriceCheck) {
  Subscriber sub;
  sub.on({1, LevelUpdate{1, Side::Sell, 105, 9, 105, 9}});
  sub.on({2, LevelUpdate{1, Side::Sell, 103, 4, 103, 4}});
  ASSERT_TRUE(sub.live());
  // Corrupted in transit: the level at 103 really became 0 (best back to 105).
  sub.on({3, LevelUpdate{1, Side::Sell, 103, 2, 105, 9}});
  EXPECT_FALSE(sub.live());
  EXPECT_EQ(sub.counters().integrity, 1u);
}

Message level(std::uint64_t seq, Price price, std::uint64_t total) {
  return {seq, LevelUpdate{1, Side::Buy, price, total, price, total}};
}

TEST(MdSubscriber, ReorderedMessagesHealWithoutASnapshot) {
  Subscriber sub;
  sub.on(level(1, 100, 5));
  sub.on(level(3, 102, 5));  // 2 is late.
  sub.on(level(4, 103, 5));
  EXPECT_FALSE(sub.live());
  EXPECT_EQ(sub.pending(), 2u);
  EXPECT_FALSE(sub.needs_snapshot());
  sub.on(level(2, 101, 5));
  EXPECT_TRUE(sub.live());
  EXPECT_EQ(sub.last_seq(), 4u);
  EXPECT_EQ(sub.depth().top(1, Side::Buy, 9).size(), 4u);
  EXPECT_EQ(sub.counters().gaps, 1u);
}

TEST(MdSubscriber, DuplicatesAreIgnored) {
  Subscriber sub;
  sub.on(level(1, 100, 5));
  sub.on(level(3, 102, 5));
  sub.on(level(1, 100, 99));
  sub.on(level(3, 102, 99));
  EXPECT_EQ(sub.counters().duplicates, 2u);
  sub.on(level(2, 101, 5));
  EXPECT_TRUE(sub.live());
  EXPECT_EQ(sub.depth().at(1, Side::Buy, 100), 5u);
}

TEST(MdSubscriber, ALostMessageKeepsTheBookStale) {
  Subscriber sub;
  sub.on(level(1, 100, 5));
  for (std::uint64_t seq = 3; seq < 50; ++seq) sub.on(level(seq, 100 + Price(seq), 5));
  EXPECT_FALSE(sub.live());
  EXPECT_EQ(sub.last_seq(), 1u);
}

TEST(MdSubscriber, OverflowMeansOnlyASnapshotCanHelp) {
  Subscriber sub;
  sub.on(level(1, 100, 5));
  const auto past = Subscriber::kMaxPending + 3;
  for (std::uint64_t seq = 3; seq <= past; ++seq) sub.on(level(seq, 100 + Price(seq), 5));
  EXPECT_EQ(sub.counters().overflow, 1u);
  EXPECT_TRUE(sub.needs_snapshot());
  sub.on(level(2, 102, 5));  // The hole closes, but one message was dropped.
  EXPECT_FALSE(sub.live());
}

TEST(MdSubscriber, AnInvalidSymbolIsAnIntegrityFailure) {
  Subscriber sub;
  sub.on({1, Trade{kMaxSymbol + 1, 100, 1}});
  EXPECT_FALSE(sub.live());
  EXPECT_TRUE(sub.needs_snapshot());
}

// A message lost for good: the subscriber stays stale until a snapshot, then
// matches the engine and follows the feed again.
TEST(MdSubscriber, ASnapshotRecoversALostMessage) {
  Market market(*sim::preset("sweepy"), 3);
  Subscriber sub;
  std::vector<Message> feed;
  for (int i = 0; i < 2'000; ++i) market.step(feed);
  for (const auto& m : feed) {
    if (m.seq != 700) sub.on(m);
  }
  ASSERT_FALSE(sub.live());
  sub.recover(snapshot_of(market.publisher, market.engine));
  ASSERT_TRUE(sub.live());
  ASSERT_EQ(sub.depth(), visible_depth(market.engine));
  EXPECT_EQ(sub.pending(), 0u);
  for (int i = 0; i < 2'000; ++i) {
    feed.clear();
    market.step(feed);
    for (const auto& m : feed) sub.on(m);
  }
  EXPECT_TRUE(sub.live());
  EXPECT_EQ(sub.depth(), visible_depth(market.engine));
  EXPECT_EQ(sub.counters().recoveries, 1u);
}

// Messages that arrive after the snapshot was taken but before it is applied
// are kept and replayed on top of it.
TEST(MdSubscriber, BufferedMessagesAfterTheSnapshotAreReplayed) {
  Market market(*sim::preset("calm"), 4);
  Subscriber sub;
  std::vector<Message> before, after;
  for (int i = 0; i < 500; ++i) market.step(before);
  const auto snap = snapshot_of(market.publisher, market.engine);
  for (int i = 0; i < 500; ++i) market.step(after);
  // Everything before the snapshot is lost; everything after arrives first.
  for (const auto& m : after) sub.on(m);
  ASSERT_FALSE(sub.live());
  sub.recover(snap);
  EXPECT_TRUE(sub.live());
  EXPECT_EQ(sub.depth(), visible_depth(market.engine));
  EXPECT_EQ(sub.last_seq(), market.publisher.seq());
}

TEST(MdSubscriber, ASnapshotOlderThanADroppedMessageIsNotEnough) {
  Subscriber sub;
  const auto past = Subscriber::kMaxPending + 10;
  for (std::uint64_t seq = 2; seq <= past; ++seq) sub.on(level(seq, 100 + Price(seq), 5));
  ASSERT_TRUE(sub.needs_snapshot());
  sub.recover({5, Depth{}});  // Older than the dropped messages near `past`.
  EXPECT_FALSE(sub.live());
  EXPECT_TRUE(sub.needs_snapshot());
  sub.recover({past, Depth{}});
  EXPECT_TRUE(sub.live());
}

TEST(MdSubscriber, ASnapshotClearsAnIntegrityFailure) {
  Subscriber sub;
  sub.on({1, LevelUpdate{1, Side::Sell, 105, 9, 104, 1}});  // Contradicts itself.
  ASSERT_TRUE(sub.needs_snapshot());
  Depth truth;
  truth.set(1, Side::Sell, 105, 9);
  sub.recover({1, truth});
  EXPECT_TRUE(sub.live());
  EXPECT_EQ(sub.depth(), truth);
}

}  // namespace
}  // namespace ome::recon
