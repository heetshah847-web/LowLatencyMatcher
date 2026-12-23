#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <variant>
#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/persist/journal.hpp"
#include "ome/persist/snapshot.hpp"
#include "ome/protocol/codec.hpp"

namespace ome {
namespace {
class RecoveryTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto pattern = (std::filesystem::temp_directory_path() / "recovery.XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    dir = pattern;
  }
  void TearDown() override {
    if (!dir.empty()) std::filesystem::remove_all(dir);
  }
  std::filesystem::path dir;
};

TEST_F(RecoveryTest, FullAndCheckpointReplayReproduceLiveEventsAndFifo) {
  const auto log = dir / "journal";
  const auto checkpoint = dir / "snapshot";
  RecordingSink live;
  std::vector<RestingOrder> before, after;
  std::size_t event_offset{};
  {
    MatchingEngine engine(live, 32);
    Journal<Bytes> journal(log);
    auto submit = [&](const Request& request) {
      const auto begin = live.events.size();
      engine.process(request);
      ASSERT_GT(live.events.size(), begin);
      ASSERT_FALSE(std::holds_alternative<Rejected>(live.events[begin]));
      journal.append(encode(frame_of(journal.size() + 1, request)));
    };
    submit(NewOrder{1, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 10, 1});
    submit(NewOrder{2, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 10, 2});
    submit(NewOrder{3, 2, Side::Sell, OrderType::Limit, TimeInForce::GTC, 120, 8, 3});
    // Size increase moves 1 behind 2. Partial fill leaves 2 first with six.
    submit(ModifyOrder{1, 1, 100, 15, 1});
    submit(NewOrder{4, 1, Side::Sell, OrderType::Market, TimeInForce::IOC, 0, 4, 4});
    journal.flush();
    before = engine.snapshot();
    ASSERT_EQ(before.size(), 3U);
    EXPECT_EQ(before.front().order.id, 2U);
    EXPECT_EQ(before.front().order.qty, 6U);
    std::vector<Bytes> records;
    for (const auto& order : before) records.push_back(encode({records.size() + 1, order}));
    save_snapshot(checkpoint, journal.size(), records);
    event_offset = live.events.size();

    // The remaining self order must cancel before the next maker fills.
    submit(NewOrder{5, 1, Side::Sell, OrderType::Market, TimeInForce::IOC, 0, 5, 2,
                    Stp::CancelOldest});
    submit(CancelOrder{3, 2, 3});
    submit(NewOrder{6, 2, Side::Sell, OrderType::Limit, TimeInForce::GTC, 118, 17, 6});
    journal.flush();
    after = engine.snapshot();
    ASSERT_EQ(after.size(), 2U);
    ASSERT_EQ(after[0].order.id, 1U);
    EXPECT_EQ(after[0].order.qty, 10U);
  }

  Journal<Bytes> journal(log);
  for (bool use_snapshot : {false, true}) {
    SCOPED_TRACE(use_snapshot);
    RecordingSink recovered;
    MatchingEngine engine(recovered, 32);
    auto apply = [&](const Bytes& bytes) {
      auto frame = decode(bytes);
      ASSERT_TRUE(frame);
      if (const auto* resting = std::get_if<RestingOrder>(&frame->message)) {
        ASSERT_TRUE(engine.restore(*resting));
        return;
      }
      auto request = request_of(*frame);
      ASSERT_TRUE(request);
      engine.process(*request);
    };
    std::uint64_t offset = 0;
    if (use_snapshot) {
      auto saved = load_snapshot<Bytes>(checkpoint);
      ASSERT_TRUE(saved);
      for (const auto& bytes : saved->second) apply(bytes);
      EXPECT_EQ(engine.snapshot(), before);
      recovered.events.clear();
      offset = saved->first;
    }
    journal.read(offset, apply);
    auto start = live.events.begin() + (use_snapshot ? event_offset : 0);
    EXPECT_EQ(recovered.events, std::vector<Event>(start, live.events.end()));
    EXPECT_EQ(engine.snapshot(), after);
    EXPECT_TRUE(engine.valid());
  }
}

// A partly filled iceberg slice must come back exactly: replaying the order
// as a fresh NewOrder would show a full peak and change the level totals.
TEST_F(RecoveryTest, SnapshotKeepsAnIcebergsVisibleAndHiddenQuantities) {
  const auto checkpoint = dir / "snapshot";
  RecordingSink live;
  MatchingEngine engine(live, 32);
  engine.process(NewOrder{1, 3, Side::Sell, OrderType::Limit, TimeInForce::GTC, 200, 900, 5,
                          Stp::None, 300});
  engine.process(NewOrder{2, 3, Side::Buy, OrderType::Market, TimeInForce::IOC, 0, 120, 6});
  const auto saved = engine.snapshot();
  ASSERT_EQ(saved.size(), 1U);
  EXPECT_EQ(saved[0].order.qty, 780U);
  EXPECT_EQ(saved[0].shown, 180U);
  std::vector<Bytes> records;
  for (const auto& order : saved) records.push_back(encode({records.size() + 1, order}));
  save_snapshot(checkpoint, 0, records);

  RecordingSink recovered;
  MatchingEngine copy(recovered, 32);
  auto loaded = load_snapshot<Bytes>(checkpoint);
  ASSERT_TRUE(loaded);
  for (const auto& bytes : loaded->second) {
    auto frame = decode(bytes);
    ASSERT_TRUE(frame);
    ASSERT_TRUE(std::holds_alternative<RestingOrder>(frame->message));
    ASSERT_TRUE(copy.restore(std::get<RestingOrder>(frame->message)));
  }
  EXPECT_EQ(copy.snapshot(), saved);
  const NewOrder sweep{3, 3, Side::Buy, OrderType::Market, TimeInForce::IOC, 0, 500, 6};
  live.events.clear();
  engine.process(sweep);
  copy.process(sweep);
  EXPECT_EQ(recovered.events, live.events);
}
}  // namespace
}  // namespace ome
