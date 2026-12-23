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
  std::vector<NewOrder> before, after;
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
    EXPECT_EQ(before.front().id, 2U);
    EXPECT_EQ(before.front().qty, 6U);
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
    ASSERT_EQ(after[0].id, 1U);
    EXPECT_EQ(after[0].qty, 10U);
  }

  Journal<Bytes> journal(log);
  for (bool use_snapshot : {false, true}) {
    SCOPED_TRACE(use_snapshot);
    RecordingSink recovered;
    MatchingEngine engine(recovered, 32);
    auto apply = [&](const Bytes& bytes) {
      auto frame = decode(bytes);
      ASSERT_TRUE(frame);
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
}  // namespace
}  // namespace ome
