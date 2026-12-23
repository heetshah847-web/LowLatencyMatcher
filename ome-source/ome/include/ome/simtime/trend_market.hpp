#pragma once
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "ome/simtime/latency_sim.hpp"
#include "ome/simtime/order_tracker.hpp"

// A small synthetic market for trying trading agents against (P40).
//
// A seeded fair-value path drifts in straight segments. A market maker quotes
// a ladder around it and refreshes the ladder on a timer; noise takers send
// IOC orders that lean towards the current drift. The fair value is
// exogenous "news": the market agents read it directly, while any agent under
// test sees only the trades and book updates they cause.
namespace ome::simtime {

// Piecewise-linear fair value in ticks. Segment lengths and the change over
// each segment are drawn from the seed; value(t) is exact integer
// interpolation, so every participant computes the same number.
class FairValue {
 public:
  struct Config {
    std::uint64_t seed = 1;
    Price start = 1000;
    Nanos segment_min = 2'000'000, segment_max = 8'000'000;
    std::int64_t change = 12;  // Each segment moves by U[-change, change] ticks.
    Price floor = 100, ceiling = 60'000;
  };

  explicit FairValue(Config c) : config_(c), rng_(Rng::stream(c.seed, 0xfa1e)) {
    if (c.segment_min <= 0 || c.segment_min > c.segment_max || c.change < 0 ||
        c.floor < 1 || c.ceiling > kMaxPrice || c.start < c.floor || c.start > c.ceiling)
      throw std::invalid_argument("invalid fair value configuration");
    knots_.push_back({0, c.start});
  }

  Price value(Nanos t) {
    if (t < 0) t = 0;
    while (knots_.back().at <= t) extend();
    auto hi = std::upper_bound(knots_.begin(), knots_.end(), t,
                               [](Nanos v, const Knot& k) { return v < k.at; });
    auto lo = hi - 1;
    const auto span = hi->at - lo->at;
    return lo->price + (hi->price - lo->price) * (t - lo->at) / span;
  }
  // Ticks per segment of the segment containing t: its sign is the trend.
  std::int64_t drift(Nanos t) {
    value(t);
    auto hi = std::upper_bound(knots_.begin(), knots_.end(), t,
                               [](Nanos v, const Knot& k) { return v < k.at; });
    return hi->price - (hi - 1)->price;
  }

 private:
  struct Knot {
    Nanos at;
    Price price;
  };
  void extend() {
    const auto& last = knots_.back();
    const auto at = last.at + rng_.between(config_.segment_min, config_.segment_max);
    const auto price = std::clamp<Price>(last.price + rng_.between(-config_.change, config_.change),
                                         config_.floor, config_.ceiling);
    knots_.push_back({at, price});
  }
  Config config_;
  Rng rng_;
  std::vector<Knot> knots_;
};

// Quotes `levels` prices each side of fair value, `half_spread` ticks away,
// one tick apart, and replaces the whole ladder every `refresh` ns.
class QuotingAgent : public Agent {
 public:
  struct Config {
    Symbol symbol = 1;
    Account account = 100;
    Price half_spread = 1;
    int levels = 5;
    Quantity size = 20;
    Nanos refresh = 200'000;
    Nanos stop = 1'000'000'000;
    OrderId first_id = 1ULL << 50;
  };
  QuotingAgent(Config c, FairValue& fair) : config_(c), fair_(fair), next_id_(c.first_id) {}

  void on_wake(Context& ctx, std::uint64_t) override {
    for (auto id : quotes_) ctx.send(CancelOrder{id, config_.symbol, config_.account});
    quotes_.clear();
    const auto mid = fair_.value(ctx.now());
    for (int i = 0; i < config_.levels; ++i) {
      quote(ctx, Side::Buy, mid - config_.half_spread - i);
      quote(ctx, Side::Sell, mid + config_.half_spread + i);
    }
    if (ctx.now() + config_.refresh <= config_.stop) ctx.wake_at(ctx.now() + config_.refresh, 0);
  }
  void on_delivery(Context&, const Delivery& d) override {
    if (d.route == Route::Private) tracker_.on(d.event, ledger_, FeeSchedule{});
  }
  [[nodiscard]] const Ledger& ledger() const { return ledger_; }

 private:
  void quote(Context& ctx, Side side, Price price) {
    if (price < 1 || price > kMaxPrice) return;
    const NewOrder n{next_id_++, config_.symbol, side, OrderType::Limit, TimeInForce::GTC,
                     price, config_.size, config_.account};
    tracker_.sent(n);
    quotes_.push_back(n.id);
    ctx.send(n);
  }
  Config config_;
  FairValue& fair_;
  OrderId next_id_;
  std::vector<OrderId> quotes_;
  OrderTracker tracker_;
  Ledger ledger_;
};

// Sends IOC orders at seeded random intervals. With probability `lean_ppm`
// the side follows the drift of the fair value, otherwise it is a coin flip,
// so prices trend while the drift lasts. Each order crosses the spread by
// `aggression` ticks beyond fair value.
class NoiseTaker : public Agent {
 public:
  struct Config {
    std::uint64_t seed = 1;
    Symbol symbol = 1;
    Account account = 200;
    Nanos gap_min = 20'000, gap_max = 120'000;
    std::uint32_t lean_ppm = 700'000;
    Quantity size_min = 1, size_max = 15;
    Price aggression = 3;
    Nanos stop = 1'000'000'000;
    OrderId first_id = 1ULL << 52;
  };
  NoiseTaker(Config c, FairValue& fair)
      : config_(c), fair_(fair), rng_(Rng::stream(c.seed, 0x7a6e)), next_id_(c.first_id) {}

  void on_wake(Context& ctx, std::uint64_t tag) override {
    if (tag != 0) {
      const auto drift = fair_.drift(ctx.now());
      Side side;
      if (drift != 0 && rng_.chance(config_.lean_ppm))
        side = drift > 0 ? Side::Buy : Side::Sell;
      else
        side = rng_.below(2) ? Side::Buy : Side::Sell;
      const auto mid = fair_.value(ctx.now());
      const auto price = std::clamp<Price>(
          side == Side::Buy ? mid + config_.aggression : mid - config_.aggression, 1, kMaxPrice);
      const auto qty = static_cast<Quantity>(rng_.between(config_.size_min, config_.size_max));
      ctx.send(NewOrder{next_id_++, config_.symbol, side, OrderType::Limit, TimeInForce::IOC,
                        price, qty, config_.account});
    }
    const auto next = ctx.now() + rng_.between(config_.gap_min, config_.gap_max);
    if (next <= config_.stop) ctx.wake_at(next, 1);
  }

 private:
  Config config_;
  FairValue& fair_;
  Rng rng_;
  OrderId next_id_;
};

}  // namespace ome::simtime
