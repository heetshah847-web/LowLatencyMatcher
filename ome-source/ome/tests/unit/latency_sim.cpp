#include <gtest/gtest.h>

#include <vector>

#include "ome/simtime/latency_sim.hpp"

namespace ome::simtime {
namespace {

NewOrder limit(OrderId id, Side side, Price price, Quantity qty, Account account) {
  return NewOrder{id, 1, side, OrderType::Limit, TimeInForce::GTC, price, qty, account};
}

Links fixed(Nanos entry, Nanos response, Nanos feed) {
  return Links{.entry = DelayModel::constant(entry),
               .response = DelayModel::constant(response),
               .feed = DelayModel::constant(feed)};
}

std::vector<const Delivery*> to(const LatencySim& sim, ParticipantId p) {
  std::vector<const Delivery*> out;
  for (const auto& d : sim.deliveries())
    if (d.participant == p) out.push_back(&d);
  return out;
}

TEST(LatencySim, KnownDelaysGiveExactTimestamps) {
  LatencySim sim(SimConfig{.matching = DelayModel::constant(200)},
                 {fixed(1000, 300, 500), fixed(2000, 700, 900)});
  sim.send(0, 0, limit(1, Side::Buy, 100, 10, 1));
  sim.send(1, 10'000, limit(2, Side::Sell, 100, 4, 2));
  sim.run();

  ASSERT_EQ(sim.requests().size(), 2U);
  const auto& bid = sim.requests()[0];
  EXPECT_EQ(bid.sent, 0);
  EXPECT_EQ(bid.arrived, 1000);
  EXPECT_EQ(bid.started, 1000);
  EXPECT_EQ(bid.done, 1200);
  const auto& ask = sim.requests()[1];
  EXPECT_EQ(ask.arrived, 12'000);
  EXPECT_EQ(ask.done, 12'200);

  // Participant 0: its ack over the response link, the public book update,
  // then its fill as maker (private) and the public trade print.
  const auto p0 = to(sim, 0);
  ASSERT_EQ(p0.size(), 5U);
  EXPECT_TRUE(std::holds_alternative<Accepted>(p0[0]->event));
  EXPECT_EQ(p0[0]->at, 1500);
  EXPECT_EQ(p0[0]->route, Route::Private);
  EXPECT_TRUE(std::holds_alternative<BookUpdate>(p0[1]->event));
  EXPECT_EQ(p0[1]->at, 1700);
  EXPECT_EQ(p0[1]->route, Route::Public);

  std::vector<Nanos> fill_times;
  for (const auto* d : p0)
    if (std::holds_alternative<Fill>(d->event)) fill_times.push_back(d->at);
  EXPECT_EQ(fill_times, (std::vector<Nanos>{12'500, 12'700}));  // Private, then public.

  // Participant 1 sees the first book update after its own feed delay.
  const auto p1 = to(sim, 1);
  EXPECT_EQ(p1.front()->at, 1200 + 900);
  for (const auto* d : p1) {
    if (std::holds_alternative<Fill>(d->event)) {
      EXPECT_TRUE(d->at == 12'200 + 700 || d->at == 12'200 + 900);
    }
  }
  EXPECT_TRUE(sim.engine().valid());
}

TEST(LatencySim, MatcherIsASingleServerQueue) {
  LatencySim sim(SimConfig{.matching = DelayModel::constant(200)}, {fixed(1000, 0, 0)});
  sim.send(0, 0, limit(1, Side::Buy, 100, 1, 1));
  sim.send(0, 0, limit(2, Side::Buy, 101, 1, 1));
  sim.send(0, 0, limit(3, Side::Buy, 102, 1, 1));
  sim.send(0, 5000, limit(4, Side::Buy, 103, 1, 1));
  sim.run();
  const auto& r = sim.requests();
  EXPECT_EQ(r[0].started, 1000);
  EXPECT_EQ(r[0].done, 1200);
  EXPECT_EQ(r[1].started, 1200);  // Queued behind the first.
  EXPECT_EQ(r[2].started, 1400);
  EXPECT_EQ(r[2].done, 1600);
  EXPECT_EQ(r[3].started, 6000);  // Idle matcher starts on arrival.
  EXPECT_EQ(sim.max_queue_depth(), 2U);
}

TEST(LatencySim, PerEventCostLengthensSweeps) {
  LatencySim sim(SimConfig{.matching = DelayModel::constant(100), .per_event = 10},
                 {fixed(0, 0, 0)});
  for (OrderId id = 1; id <= 3; ++id) sim.send(0, 0, limit(id, Side::Sell, 100, 1, 1));
  sim.send(0, 1000, limit(9, Side::Buy, 100, 3, 2));
  sim.run();
  // A resting order emits Accepted and BookUpdate: 100 + 2 * 10.
  EXPECT_EQ(sim.requests()[0].done - sim.requests()[0].started, 120);
  // The sweep emits Accepted, 3 fills and 3 book updates.
  const auto& sweep = sim.requests()[3];
  EXPECT_EQ(sweep.events, 7U);
  EXPECT_EQ(sweep.done - sweep.started, 170);
}

TEST(LatencySim, RejectsInvalidConfiguration) {
  EXPECT_THROW(LatencySim(SimConfig{.matching = DelayModel{.base = -1}}, {}),
               std::invalid_argument);
  EXPECT_THROW(LatencySim(SimConfig{}, {Links{.entry = DelayModel{.jitter = -5}}}),
               std::invalid_argument);
  LatencySim sim(SimConfig{}, {fixed(0, 0, 0)});
  EXPECT_THROW(sim.send(1, 0, limit(1, Side::Buy, 1, 1, 1)), std::out_of_range);
  sim.send(0, 10, limit(1, Side::Buy, 1, 1, 1));
  sim.run();
  EXPECT_THROW(sim.send(0, 5, limit(2, Side::Buy, 1, 1, 1)), std::invalid_argument);
}

}  // namespace
}  // namespace ome::simtime
