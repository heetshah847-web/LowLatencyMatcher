#include <gtest/gtest.h>

#include "ome/core/matching_engine.hpp"
#include "ome/recon/channel.hpp"
#include "ome/recon/subscriber.hpp"
#include "ome/sim/generator.hpp"

namespace ome::recon {
namespace {

Message nth(std::uint64_t seq) { return {seq, Trade{1, 100, 1}}; }

TEST(MdChannel, PerfectLinkDeliversEverythingInOrder) {
  Channel link({}, 1);
  std::vector<Message> out;
  for (std::uint64_t s = 1; s <= 100; ++s) link.send(nth(s), out);
  ASSERT_EQ(out.size(), 100u);
  for (std::uint64_t s = 1; s <= 100; ++s) EXPECT_EQ(out[s - 1].seq, s);
}

TEST(MdChannel, FaultsHappenAtRoughlyTheirRatesAndAreSeeded) {
  Faults f{.drop = 50'000, .duplicate = 50'000, .delay = 100'000};
  auto run = [&](std::uint64_t seed) {
    Channel link(f, seed);
    std::vector<Message> out;
    for (std::uint64_t s = 1; s <= 100'000; ++s) link.send(nth(s), out);
    link.flush(out);
    return std::pair{out, link.dropped()};
  };
  const auto [out, dropped] = run(9);
  EXPECT_NEAR(double(dropped) / 100'000, 0.05, 0.005);
  // Delivered = sent - dropped + duplicates; ~5% of the remainder doubled.
  EXPECT_NEAR(double(out.size()) / (100'000 - dropped), 1.05, 0.005);
  std::size_t late = 0;
  for (std::size_t i = 1; i < out.size(); ++i) late += out[i].seq < out[i - 1].seq;
  EXPECT_GT(late, 1'000u);
  EXPECT_EQ(out, run(9).first);
}

// Done when: the subscriber matches the engine's visible depth at checkpoints
// and marks its book stale after a sequence gap. Over a lossy, duplicating,
// reordering link, whenever the subscriber says Live and has caught up with
// the publisher, its book is exactly the engine's.
TEST(MdChannel, LiveAndCaughtUpAlwaysMeansExactlyRight) {
  for (auto s : sim::kPresets) {
    s.symbols = 3;
    s.max_live = 2'000;
    RecordingSink sink;
    MatchingEngine<RecordingSink> engine(sink, s.max_live + 1);
    sim::Generator generator(s, 5);
    Publisher publisher;
    Channel link({.drop = 2'000, .duplicate = 5'000, .delay = 20'000}, 6);
    Subscriber sub;
    std::vector<Message> sent, arrived;
    int checked = 0, stale_for = 0;
    for (int i = 0; i < 40'000; ++i) {
      sink.events.clear();
      engine.process(generator.next().request);
      sent.clear();
      for (const auto& e : sink.events) {
        generator.observe(e);
        publisher.publish(e, sent);
      }
      arrived.clear();
      for (const auto& m : sent) link.send(m, arrived);
      for (const auto& m : arrived) sub.on(m);
      // Wait a little for late messages; then ask for a snapshot.
      stale_for = sub.live() ? 0 : stale_for + 1;
      if (sub.needs_snapshot() || stale_for > 16) {
        sub.recover(snapshot_of(publisher, engine));
        stale_for = 0;
      }
      // Comparing against the engine costs a full snapshot, so sample 1 in 8.
      if (sub.live() && sub.last_seq() == publisher.seq() && i % 8 == 0) {
        ++checked;
        ASSERT_EQ(sub.depth(), visible_depth(engine)) << s.name << " request " << i;
      }
    }
    EXPECT_GT(checked, 500) << s.name;
    EXPECT_GT(sub.counters().gaps, 0u) << s.name;
    EXPECT_GT(sub.counters().recoveries, 0u) << s.name;
    EXPECT_GT(sub.counters().duplicates, 0u) << s.name;
  }
}

// Corruption is different: an update carries an absolute total, so a wrong
// total on a level below the best is invisible to the best-price check until
// that level changes again. The top of book is still always right.
TEST(MdChannel, CorruptionBelowTheBestCanHideButTheTopIsAlwaysRight) {
  auto s = *sim::preset("wide");
  s.symbols = 2;
  s.max_live = 2'000;
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine(sink, s.max_live + 1);
  sim::Generator generator(s, 8);
  Publisher publisher;
  Channel link({.corrupt = 20'000}, 9);
  Subscriber sub;
  std::vector<Message> sent, arrived;
  int wrong_depth = 0;
  for (int i = 0; i < 40'000; ++i) {
    sink.events.clear();
    engine.process(generator.next().request);
    sent.clear();
    for (const auto& e : sink.events) {
      generator.observe(e);
      publisher.publish(e, sent);
    }
    arrived.clear();
    for (const auto& m : sent) link.send(m, arrived);
    for (const auto& m : arrived) sub.on(m);
    if (sub.needs_snapshot()) sub.recover(snapshot_of(publisher, engine));
    if (!sub.live() || i % 8) continue;
    const auto truth = visible_depth(engine);
    wrong_depth += sub.depth() != truth;
    for (Symbol sym = 1; sym <= 2; ++sym)
      for (auto side : {Side::Buy, Side::Sell})
        ASSERT_EQ(sub.depth().best(sym, side), truth.best(sym, side)) << "request " << i;
  }
  EXPECT_GT(link.corrupted(), 0u);
  EXPECT_GT(sub.counters().integrity, 0u);
  EXPECT_GT(wrong_depth, 0);  // The documented limitation is real.
}

}  // namespace
}  // namespace ome::recon
