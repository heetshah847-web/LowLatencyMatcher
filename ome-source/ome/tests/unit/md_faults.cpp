#include <gtest/gtest.h>

#include <memory>
#include <random>

#include "ome/core/matching_engine.hpp"
#include "ome/md/lossy.hpp"
#include "ome/md/publisher.hpp"
#include "ome/md/subscriber.hpp"

namespace ome::md {
namespace {
struct LocalRecovery : RecoverySource {
  Publisher* publisher = nullptr;
  std::vector<Buffer> request(const RecoveryRequest& r) override {
    if (r.kind == RecoveryRequest::Kind::Snapshot) return publisher->snapshot();
    return publisher->retransmit(r.from, r.count);
  }
};

// Seeded mix of resting limits, market orders, cancels and modifies on four
// symbols around a common mid, so books both rest and trade.
class Orders {
 public:
  explicit Orders(std::uint64_t seed) : random_(seed) {}
  Request next() {
    const auto k = random_() % 100;
    if (k < 60 || live_.size() < 8) {
      const Symbol symbol = 1 + random_() % 4;
      const auto side = random_() % 2 ? Side::Buy : Side::Sell;
      const Price offset = static_cast<Price>(random_() % 24) - 4;
      const Price price = side == Side::Buy ? 1000 - offset : 1000 + offset;
      const Quantity qty = 1 + random_() % 20;
      if (live_.size() > 4096) live_.erase(live_.begin(), live_.begin() + 1024);
      live_.push_back({++id_, symbol});
      if (k < 6)
        return NewOrder{id_, symbol, side, OrderType::Market, TimeInForce::IOC, 0, qty * 3, 2};
      return NewOrder{id_, symbol, side, OrderType::Limit, TimeInForce::GTC, price, qty, 1};
    }
    const auto i = random_() % live_.size();
    const auto [id, symbol] = live_[i];
    if (k < 88) {
      live_[i] = live_.back();
      live_.pop_back();
      return CancelOrder{id, symbol, 1};
    }
    return ModifyOrder{id, symbol, 990 + static_cast<Price>(random_() % 20),
                       static_cast<Quantity>(1 + random_() % 20), 1};
  }

 private:
  std::mt19937_64 random_;
  std::vector<std::pair<OrderId, Symbol>> live_;
  OrderId id_ = 0;
};

// The level book implied by the engine's resting orders.
template <class Engine>
LevelBook levels_of(const Engine& engine) {
  std::map<LevelBook::Key, std::uint64_t> totals;
  for (const auto& r : engine.snapshot())
    totals[{r.order.symbol, r.order.side, r.order.price}] += r.shown;
  LevelBook book;
  for (const auto& [k, total] : totals) book.apply({k.symbol, k.side, k.price, total});
  return book;
}

struct Lane {
  const char* name;
  Faults faults;
  std::uint64_t join_at = 0;                  // Requests before the subscriber listens.
  std::uint64_t outage_from = 0, outage_to = 0;  // Requests during which nothing arrives.
  bool listening(std::uint64_t now) const {
    return now >= join_at && (now < outage_from || now >= outage_to);
  }
};

TEST(MdFaults, SubscribersConvergeUnderSeededFaults) {
  const std::vector<Lane> lanes{
      {"clean", {}},
      {"drop", {.drop = 0.05}},
      {"dup+reorder", {.duplicate = 0.1, .reorder = 0.1}},
      {"mixed, long delays",
       {.drop = 0.02, .duplicate = 0.02, .reorder = 0.05, .max_delay = 20}},
      {"late joiner", {.drop = 0.01}, 9'000},
      {"outage", {.reorder = 0.02}, 0, 12'000, 17'000},
  };
  constexpr std::uint64_t kRequests = 30'000, kCheckpoint = 1'000;
  for (std::uint64_t seed : {1, 2, 3}) {
    SCOPED_TRACE(seed);
    std::uint64_t now = 0;
    std::vector<std::unique_ptr<Subscriber>> subs;
    std::vector<std::unique_ptr<LossyChannel>> links;
    LocalRecovery recovery;
    Publisher publisher(
        29, [&](std::span<const std::byte> bytes) {
          for (std::size_t i = 0; i < lanes.size(); ++i) {
            if (lanes[i].listening(now)) links[i]->send(bytes);
          }
        },
        2048);
    recovery.publisher = &publisher;
    for (std::size_t i = 0; i < lanes.size(); ++i) {
      subs.push_back(std::make_unique<Subscriber>(&recovery));
      links.push_back(std::make_unique<LossyChannel>(
          lanes[i].faults, seed * 100 + i,
          [sub = subs.back().get()](std::span<const std::byte> b) { sub->on_packet(b); }));
    }
    MatchingEngine<Publisher> engine(publisher);
    Orders orders(seed);
    for (now = 0; now < kRequests; ++now) {
      engine.process(orders.next());
      publisher.flush();
      if ((now + 1) % kCheckpoint) continue;
      ASSERT_EQ(publisher.book(), levels_of(engine));
      for (std::size_t i = 0; i < lanes.size(); ++i) {
        if (!lanes[i].listening(now)) continue;
        SCOPED_TRACE(lanes[i].name);
        auto& sub = *subs[i];
        // Heartbeats travel the lossy link too; keep sending until one gets
        // through and every gap it reveals has been recovered.
        auto behind = [&] {
          return sub.stale() || sub.expected() != publisher.last_seq() + 1;
        };
        for (int beat = 0; beat < 50 && behind(); ++beat) {
          publisher.heartbeat();
          links[i]->flush();
          sub.poll();
        }
        ASSERT_FALSE(sub.stale()) << "at request " << now;
        ASSERT_EQ(sub.expected(), publisher.last_seq() + 1);
        ASSERT_EQ(sub.book(), publisher.book()) << "at request " << now;
        ASSERT_EQ(sub.book().digest(), publisher.book().digest());
      }
    }
    const auto& clean = subs[0]->health();
    EXPECT_EQ(clean.gaps + clean.duplicates + clean.reordered + clean.retransmit_requests, 0u);
    EXPECT_EQ(clean.snapshots, 1u);
    EXPECT_GT(publisher.stats().messages, 40'000u);
    for (std::size_t i = 1; i < lanes.size(); ++i) {
      const auto& h = subs[i]->health();
      const auto& f = links[i]->stats();
      SCOPED_TRACE(lanes[i].name);
      if (lanes[i].faults.drop > 0) {
        EXPECT_GT(f.dropped, 0u);
        EXPECT_GT(h.gaps, 0u);
        EXPECT_GT(h.retransmitted, 0u);
      }
      if (lanes[i].faults.duplicate > 0) {
        EXPECT_GT(h.duplicates, 0u);
      }
      if (lanes[i].faults.reorder > 0) {
        EXPECT_GT(h.reordered, 0u);
      }
      EXPECT_EQ(h.malformed + h.foreign + h.recovery_failures, 0u);
      EXPECT_LE(h.buffered_peak, SubscriberConfig{}.reorder_capacity);
    }
    // History holds 2,048 messages, far fewer than the outage hides.
    EXPECT_GE(subs[5]->health().snapshots, 2u);
    EXPECT_GE(subs[4]->health().snapshots, 1u);
  }
}

TEST(MdFaults, ChannelIsDeterministic) {
  auto run = [](std::uint64_t seed) {
    std::vector<std::uint8_t> out;
    LossyChannel link({.drop = 0.2, .duplicate = 0.2, .reorder = 0.3}, seed,
                      [&](std::span<const std::byte> b) {
                        out.push_back(std::to_integer<std::uint8_t>(b[0]));
                      });
    for (unsigned i = 0; i < 200; ++i) {
      const std::byte b{static_cast<std::uint8_t>(i)};
      link.send(std::span(&b, 1));
    }
    link.flush();
    const auto& s = link.stats();
    EXPECT_EQ(s.delivered, s.offered - s.dropped + s.duplicated);
    return out;
  };
  EXPECT_EQ(run(5), run(5));
  EXPECT_NE(run(5), run(6));
  const auto out = run(5);
  EXPECT_FALSE(std::is_sorted(out.begin(), out.end()));
}
}  // namespace
}  // namespace ome::md
