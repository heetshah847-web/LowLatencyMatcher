#pragma once
#include <algorithm>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

#include "ome/simtime/latency_sim.hpp"
#include "ome/simtime/order_tracker.hpp"
#include "ome/simtime/price_window.hpp"

// P40 momentum bot: buys after the traded price has risen and sells after it
// has fallen, over a configurable observation window.
//
// It runs as a LatencySim Agent, so everything it knows arrived through its
// own feed and response links, at the delivery time. Its decisions are a
// function of those deliveries, its timers and its configuration only: no
// wall clock, no randomness, no engine access.
namespace ome::simtime {

struct MomentumConfig {
  Symbol symbol = 1;
  Account account = 0;
  Nanos lookback = 1'000'000;      // Observation window.
  std::int64_t threshold = 3;      // Ticks the price must move to act.
  Nanos poll = 100'000;            // Re-evaluate this often even without trades.
  // Last time the poll timer re-arms. Polling forever would keep the event
  // queue non-empty, so an unbounded LatencySim::run() would never return.
  Nanos stop = 1'000'000'000;
  Nanos cooldown = 250'000;        // Minimum time between two orders.
  Nanos think = 0;                 // Decision-to-send delay (compute time).
  Quantity clip = 10;              // Order size.
  std::int64_t max_position = 50;  // Hard limit on |position + open orders|.
  Price slippage = 2;              // Limit price = last trade +/- slippage.
  TimeInForce tif = TimeInForce::IOC;  // IOC or FOK.
  OrderId first_id = 1ULL << 40;       // Start of this bot's id range.
  FeeSchedule fees{};

  [[nodiscard]] bool valid() const {
    return symbol >= 1 && symbol <= kMaxSymbol && lookback > 0 && threshold > 0 && poll > 0 &&
           stop >= 0 && cooldown >= 0 && think >= 0 && clip > 0 && max_position >= clip &&
           slippage >= 0 && tif != TimeInForce::GTC && first_id > 0 && fees.valid();
  }
};

// One order the bot decided to send.
struct Decision {
  Nanos decided{};   // When the signal fired.
  Nanos sent{};      // When the order went to the entry link.
  std::int64_t move{};
  NewOrder order;
  bool operator==(const Decision&) const = default;
};

class MomentumBot : public Agent {
 public:
  explicit MomentumBot(MomentumConfig config) : config_(config), window_(config.lookback) {
    if (!config_.valid()) throw std::invalid_argument("invalid momentum configuration");
    next_id_ = config_.first_id;
  }

  void on_wake(Context& ctx, std::uint64_t tag) override {
    if (tag == kThink) {
      if (pending_) send(ctx, *pending_);
      pending_.reset();
      return;
    }
    evaluate(ctx);
    if (ctx.now() + config_.poll <= config_.stop) ctx.wake_at(ctx.now() + config_.poll, kPoll);
  }

  void on_delivery(Context& ctx, const Delivery& d) override {
    // The simulator delivers at the delivery time; anything else would mean
    // the bot is being shown an event before it could have arrived.
    if (d.at != ctx.now()) throw std::logic_error("delivery outside its arrival time");
    ++seen_;
    if (d.route == Route::Private) {
      tracker_.on(d.event, ledger_, config_.fees);
      return;
    }
    if (const auto* f = std::get_if<Fill>(&d.event); f && f->symbol == config_.symbol) {
      window_.observe(ctx.now(), f->price);
      evaluate(ctx);
    }
  }

  [[nodiscard]] const Ledger& ledger() const { return ledger_; }
  [[nodiscard]] const OrderTracker& orders() const { return tracker_; }
  [[nodiscard]] const std::vector<Decision>& decisions() const { return decisions_; }
  [[nodiscard]] std::optional<Price> last_price() const { return window_.last(); }
  [[nodiscard]] std::uint64_t risk_refusals() const { return risk_refusals_; }
  [[nodiscard]] std::uint64_t events_seen() const { return seen_; }
  [[nodiscard]] const MomentumConfig& config() const { return config_; }

 private:
  static constexpr std::uint64_t kPoll = 0, kThink = 1;

  void evaluate(Context& ctx) {
    const auto now = ctx.now();
    const auto move = window_.move(now);
    if (!move || pending_) return;
    if (last_decision_ && now - *last_decision_ < config_.cooldown) return;
    Side side;
    if (*move >= config_.threshold)
      side = Side::Buy;
    else if (*move <= -config_.threshold)
      side = Side::Sell;
    else
      return;
    // Worst case if every open order filled, using what we know now.
    const std::int64_t clip = config_.clip;
    const bool breach =
        side == Side::Buy
            ? ledger_.position + tracker_.open(Side::Buy) + clip > config_.max_position
            : ledger_.position - tracker_.open(Side::Sell) - clip < -config_.max_position;
    if (breach) {
      ++risk_refusals_;
      return;
    }
    const auto last = *window_.last();
    const auto price = std::clamp<Price>(
        side == Side::Buy ? last + config_.slippage : last - config_.slippage, 1, kMaxPrice);
    Decision d{now, now, *move,
               NewOrder{next_id_++, config_.symbol, side, OrderType::Limit, config_.tif, price,
                        config_.clip, config_.account}};
    last_decision_ = now;
    if (config_.think == 0) {
      send(ctx, d);
    } else {
      pending_ = d;
      ctx.wake_at(now + config_.think, kThink);
    }
  }

  void send(Context& ctx, Decision d) {
    d.sent = ctx.now();
    tracker_.sent(d.order);
    ctx.send(d.order);
    decisions_.push_back(d);
  }

  MomentumConfig config_;
  PriceWindow window_;
  OrderTracker tracker_;
  Ledger ledger_;
  std::vector<Decision> decisions_;
  std::optional<Decision> pending_;
  std::optional<Nanos> last_decision_;
  OrderId next_id_{};
  std::uint64_t risk_refusals_ = 0, seen_ = 0;
};

}  // namespace ome::simtime
