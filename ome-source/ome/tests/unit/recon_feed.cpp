#include <gtest/gtest.h>

#include "ome/core/matching_engine.hpp"
#include "ome/recon/feed.hpp"

namespace ome::recon {
namespace {

NewOrder limit(OrderId id, Side side, Price price, Quantity qty, Account account) {
  return {id, 1, side, OrderType::Limit, TimeInForce::GTC, price, qty, account};
}

struct Rig {
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine{sink, 64};
  Publisher publisher;
  std::vector<Message> feed;
  void send(const Request& r) {
    sink.events.clear();
    engine.process(r);
    for (const auto& e : sink.events) publisher.publish(e, feed);
  }
};

TEST(MdFeed, PublishesOnlyPublicFactsWithContiguousSequence) {
  Rig rig;
  rig.send(limit(1, Side::Sell, 101, 10, 7));
  rig.send(limit(2, Side::Sell, 101, 5, 8));
  rig.send(limit(3, Side::Buy, 101, 12, 9));  // Fills 10 from #1 and 2 from #2.
  rig.send(CancelOrder{2, 1, 8});
  rig.send(CancelOrder{99, 1, 8});  // Rejected: nothing public.
  const std::vector<Message> expected{
      {1, LevelUpdate{1, Side::Sell, 101, 10, 101, 10}},
      {2, LevelUpdate{1, Side::Sell, 101, 15, 101, 15}},
      {3, Trade{1, 101, 10}},
      {4, LevelUpdate{1, Side::Sell, 101, 5, 101, 5}},
      {5, Trade{1, 101, 2}},
      {6, LevelUpdate{1, Side::Sell, 101, 3, 101, 3}},
      {7, LevelUpdate{1, Side::Sell, 101, 0, 0, 0}},
  };
  EXPECT_EQ(rig.feed, expected);
  EXPECT_EQ(rig.publisher.seq(), 7u);
}

TEST(MdFeed, IcebergReserveNeverAppearsOnTheFeed) {
  Rig rig;
  auto iceberg = limit(1, Side::Buy, 100, 1'000, 1);
  iceberg.display = 50;
  rig.send(iceberg);
  ASSERT_EQ(rig.feed.size(), 1u);
  EXPECT_EQ(std::get<LevelUpdate>(rig.feed[0].body).total, 50u);
}

}  // namespace
}  // namespace ome::recon
