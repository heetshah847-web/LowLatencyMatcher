#include <gtest/gtest.h>

#include "ome/core/matching_engine.hpp"
#include "ome/md/subscriber.hpp"
#include "ome/sim/generator.hpp"

namespace ome::md {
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

}  // namespace
}  // namespace ome::md
