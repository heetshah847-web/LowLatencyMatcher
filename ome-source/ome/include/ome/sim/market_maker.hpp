#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <variant>
#include <vector>

#include "ome/contracts/types.hpp"
#include "ome/sim/ledger.hpp"
#include "ome/sim/market_view.hpp"
#include "ome/sim/quote.hpp"

namespace ome::sim {

// A two-sided simulated market maker on one symbol. It keeps at most one
// GTC limit order per side, learns about the market only from engine events
// and turns quote() targets into New, Modify and Cancel requests.
//
// Feed it every event the engine emits, in order, with on(); call requote()
// whenever it may act. Own orders are tracked from the requests it sends, so
// the caller must submit every returned request, in order, before the next
// event: the in-process simulation is synchronous, and so is a client that
// waits for each response.
//
// Hard limit: with B open buy units and A open sell units it keeps
// position + B <= limit and position - A >= -limit after every request and
// event, because a fill moves one unit from B (or A) into the position.
class MarketMaker {
 public:
  struct Order {
    OrderId id = 0;
    Price price = 0;
    Quantity qty = 0;  // Open quantity; 0 means no order on this side.
    bool operator==(const Order&) const = default;
  };
  struct Counters {
    std::uint64_t news = 0, modifies = 0, cancels = 0, rejects = 0, requotes = 0;
    bool operator==(const Counters&) const = default;
  };

  MarketMaker(Symbol symbol, Account account, QuoteConfig config, Fees fees, OrderId first_id)
      : symbol_(symbol), account_(account), config_(config), fees_(fees), next_(first_id),
        view_(symbol) {}

  void on(const Event& e) {
    std::visit([this](const auto& x) { handle(x); }, e);
    view_.on(e);  // After own bookkeeping, so a fill sees the pre-trade mid.
  }
  template <class T>
    requires(!std::is_same_v<T, Event>)
  void on(const T& e) {
    handle(e);
    view_.on(e);
  }

  // Fair value: the mid of the rest of the market, else the last trade,
  // else the configured start.
  [[nodiscard]] Money fair() const {
    const auto bid = touch(Side::Buy), ask = touch(Side::Sell);
    if (bid && ask) return mid_of(bid, ask);
    if (view_.last_trade()) return money(view_.last_trade());
    return money(config_.start);
  }
  [[nodiscard]] Quote target() const {
    return quote(config_, fair(), ledger_.position, touch(Side::Buy), touch(Side::Sell));
  }
  // The requests that move the live orders to target(); empty if they match.
  std::vector<Request> requote() {
    std::vector<Request> out;
    const auto t = target();
    // Move the side that is in the way first: a new bid at or above the live
    // ask would trade with it, and self-trade prevention would cancel the
    // bid. Both cannot be in the way because t.bid < t.ask.
    const auto& ask = orders_[index(Side::Sell)];
    if (t.bid_qty && ask.qty && t.bid >= ask.price) {
      adjust(Side::Sell, t.ask, t.ask_qty, out);
      adjust(Side::Buy, t.bid, t.bid_qty, out);
    } else {
      adjust(Side::Buy, t.bid, t.bid_qty, out);
      adjust(Side::Sell, t.ask, t.ask_qty, out);
    }
    if (!out.empty()) ++counters_.requotes;
    return out;
  }
  // Cancels both quotes, for the end of a session.
  std::vector<Request> withdraw() {
    std::vector<Request> out;
    adjust(Side::Buy, 0, 0, out);
    adjust(Side::Sell, 0, 0, out);
    return out;
  }

  [[nodiscard]] const Ledger& ledger() const { return ledger_; }
  [[nodiscard]] const MarketView& view() const { return view_; }
  [[nodiscard]] const Order& order(Side s) const { return orders_[index(s)]; }
  [[nodiscard]] const Counters& counters() const { return counters_; }
  [[nodiscard]] const QuoteConfig& config() const { return config_; }
  [[nodiscard]] Account account() const { return account_; }
  [[nodiscard]] bool owns(OrderId id) const {
    return id && (id == orders_[0].id || id == orders_[1].id);
  }
  // Worst case positions if every open unit filled.
  [[nodiscard]] std::int64_t worst_long() const { return ledger_.position + orders_[0].qty; }
  [[nodiscard]] std::int64_t worst_short() const { return ledger_.position - orders_[1].qty; }
  // Best price another participant shows on a side (0 if none).
  [[nodiscard]] Price touch(Side s) const {
    const auto& o = orders_[index(s)];
    return view_.best_excluding(s, o.price, o.qty);
  }
  // Mark for profit and loss: the full book's mid, else the last trade, else
  // the start price.
  [[nodiscard]] Money mark() const {
    if (const auto mid = view_.mid()) return mid;
    return money(view_.last_trade() ? view_.last_trade() : config_.start);
  }

 private:
  static constexpr std::size_t index(Side s) { return s == Side::Buy ? 0 : 1; }
  Order* find(OrderId id) {
    for (auto& o : orders_)
      if (o.qty && o.id == id) return &o;
    return nullptr;
  }
  Side side_of(const Order* o) const { return o == &orders_[0] ? Side::Buy : Side::Sell; }

  void adjust(Side s, Price price, Quantity qty, std::vector<Request>& out) {
    auto& o = orders_[index(s)];
    if (o.qty == qty && (!qty || o.price == price)) return;
    if (!qty) {
      out.push_back(CancelOrder{o.id, symbol_, account_});
      ++counters_.cancels;
      o = {};
    } else if (!o.qty) {
      o = {next_++, price, qty};
      out.push_back(NewOrder{o.id, symbol_, s, OrderType::Limit, TimeInForce::GTC, price, qty,
                             account_, Stp::CancelNewest});
      ++counters_.news;
    } else {
      o.price = price;
      o.qty = qty;
      out.push_back(ModifyOrder{o.id, symbol_, price, qty, account_});
      ++counters_.modifies;
    }
  }

  void handle(const Fill& f) {
    if (f.symbol != symbol_) return;
    const bool maker = find(f.maker) != nullptr;
    auto* o = maker ? find(f.maker) : find(f.taker);
    if (!o) return;
    const auto mid = view_.mid();
    const auto last = view_.last_trade();
    ledger_.fill(side_of(o), f.price, f.qty, maker, mid ? mid : (last ? money(last) : 0), fees_,
                 !mid);
    o->qty = f.qty >= o->qty ? 0 : o->qty - f.qty;
  }
  void handle(const Cancelled& c) {
    if (c.symbol != symbol_) return;
    if (auto* o = find(c.id)) *o = {};
  }
  void handle(const Rejected& r) {
    if (r.symbol != symbol_) return;
    if (auto* o = find(r.id)) {
      *o = {};
      ++counters_.rejects;
    }
  }
  template <class T>
  void handle(const T&) {}

  Symbol symbol_;
  Account account_;
  QuoteConfig config_;
  Fees fees_;
  OrderId next_;
  MarketView view_;
  Ledger ledger_;
  std::array<Order, 2> orders_{};
  Counters counters_;
};

}  // namespace ome::sim
