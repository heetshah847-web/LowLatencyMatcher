#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <variant>
#include <vector>

#include "ome/contracts/types.hpp"

namespace ome::risk {
// What check() set aside for one request until settle() sees its events.
// A new order is registered at full size (`inserted`). A modification holds
// any increase over the order's reservation at check time.
struct Hold {
  bool inserted = false;
  bool deferred = false;  // A new order whose ID was live at check time.
  Account account = 0;
  Symbol symbol = 0;
  std::uint64_t notional = 0, buy = 0, sell = 0;
  bool operator==(const Hold&) const = default;
};

// Pre-trade risk for every account, kept by the single thread that admits
// requests (the gateway), so one account's limits hold across all shards.
//
// Reservation: each open order reserves qty x price notional (kMaxPrice for
// a market order) and qty units of worst-case position on its side. check()
// reserves before the request is dispatched; settle() then applies the
// engine's events in order: a rejection removes the reservation, fills and
// cancels release it unit by unit at the reserved price, and a modification
// replaces it. Between check() and settle() the totals only overstate what
// the engine holds, so later checks in the same batch stay safe.
//
// Invalid requests (bad symbol, zero quantity, price out of range) and
// requests for unknown or foreign orders pass unchecked: the engine rejects
// them and nothing is reserved.
class RiskBook {
 public:
  void set_limits(const RiskLimits& limits) { default_ = limits; }
  void set_limits(Account account, const RiskLimits& limits) { limits_[account] = limits; }
  [[nodiscard]] const RiskLimits& limits(Account account) const {
    auto it = limits_.find(account);
    return it == limits_.end() ? default_ : it->second;
  }

  // Returns Reason::Risk and changes nothing if the request would break a
  // limit; otherwise reserves for it and fills in `hold`.
  [[nodiscard]] std::optional<Reason> check(const Request& request, Hold& hold) {
    hold = {};
    if (const auto* n = std::get_if<NewOrder>(&request)) return add(*n, hold, true);
    if (const auto* m = std::get_if<ModifyOrder>(&request)) return modify(*m, hold, true);
    return std::nullopt;
  }
  // check() without limits, for journal replay: the journal holds requests
  // that were admitted under the limits of their day.
  void admit(const Request& request, Hold& hold) {
    hold = {};
    if (const auto* n = std::get_if<NewOrder>(&request)) add(*n, hold, false);
    if (const auto* m = std::get_if<ModifyOrder>(&request)) modify(*m, hold, false);
  }
  // Releases the hold and applies the request's events in order.
  void settle(const Request& request, const Hold& hold, std::span<const Event> events) {
    // The order may be gone by now (filled earlier in the batch), so the hold
    // names its own account and symbol.
    if (hold.symbol) {
      auto& t = totals(hold.account);
      t.notional -= hold.notional;
      t.symbols[hold.symbol - 1].buy -= hold.buy;
      t.symbols[hold.symbol - 1].sell -= hold.sell;
    }
    for (const auto& event : events) {
      if (std::holds_alternative<Accepted>(event) && hold.deferred) {
        Hold ignored;
        add(std::get<NewOrder>(request), ignored, false);
      } else if (std::holds_alternative<Rejected>(event)) {
        if (hold.inserted) remove(std::get<NewOrder>(request).id);
      } else if (const auto* f = std::get_if<Fill>(&event)) {
        fill(f->maker, f->qty);
        fill(f->taker, f->qty);
      } else if (const auto* c = std::get_if<Cancelled>(&event)) {
        remove(c->id);
      } else if (const auto* e = std::get_if<Modified>(&event)) {
        if (auto it = orders_.find(e->id); it != orders_.end()) reprice(it->second, e->price, e->qty);
      }
    }
  }

  // Recovery: a resting order from a snapshot, or a position.
  bool restore(const NewOrder& order) {
    if (orders_.contains(order.id)) return false;
    Hold hold;
    return !add(order, hold, false) && hold.inserted;
  }
  void restore(const Position& p) {
    if (p.symbol && p.symbol <= kMaxSymbol) state(p.account, p.symbol).position = p.qty;
  }

  [[nodiscard]] std::uint64_t open_notional(Account account) const {
    auto it = accounts_.find(account);
    return it == accounts_.end() ? 0 : it->second.notional;
  }
  [[nodiscard]] std::int64_t position(Account account, Symbol symbol) const {
    auto it = accounts_.find(account);
    return it == accounts_.end() ? 0 : it->second.symbols.at(symbol - 1).position;
  }
  // Open units on one side: what worst-case position adds to `position`.
  [[nodiscard]] std::uint64_t open_qty(Account account, Symbol symbol, Side side) const {
    auto it = accounts_.find(account);
    if (it == accounts_.end()) return 0;
    const auto& s = it->second.symbols.at(symbol - 1);
    return side == Side::Buy ? s.buy : s.sell;
  }
  // Every non-zero position, sorted by account then symbol.
  [[nodiscard]] std::vector<Position> positions() const {
    std::vector<Position> out;
    for (const auto& [account, a] : accounts_)
      for (Symbol s = 1; s <= kMaxSymbol; ++s)
        if (a.symbols[s - 1].position) out.push_back({account, s, a.symbols[s - 1].position});
    std::sort(out.begin(), out.end(), [](const auto& x, const auto& y) {
      return x.account != y.account ? x.account < y.account : x.symbol < y.symbol;
    });
    return out;
  }
  [[nodiscard]] std::size_t size() const { return orders_.size(); }
  // With no request between check() and settle(): every total equals the sum
  // over the reservations it covers.
  [[nodiscard]] bool valid() const {
    std::unordered_map<Account, Totals> sums;
    for (const auto& [id, o] : orders_) {
      auto& a = sums[o.account];
      a.notional += o.price * static_cast<std::uint64_t>(o.qty);
      (o.side == Side::Buy ? a.symbols[o.symbol - 1].buy : a.symbols[o.symbol - 1].sell) +=
          o.qty;
    }
    for (const auto& [account, a] : accounts_) {
      const auto& s = sums[account];
      if (a.notional != s.notional) return false;
      for (std::size_t i = 0; i < kMaxSymbol; ++i)
        if (a.symbols[i].buy != s.symbols[i].buy || a.symbols[i].sell != s.symbols[i].sell)
          return false;
    }
    for (const auto& [account, s] : sums)
      if (!accounts_.contains(account)) return false;
    return true;
  }

 private:
  struct Reservation {
    Account account;
    Symbol symbol;
    Side side;
    std::uint64_t price;  // Per unit: the limit, or kMaxPrice at market.
    Quantity qty;
  };
  struct PerSymbol {
    std::int64_t position = 0;
    std::uint64_t buy = 0, sell = 0;
  };
  struct Totals {
    std::uint64_t notional = 0;
    std::array<PerSymbol, kMaxSymbol> symbols{};
  };

  Totals& totals(Account account) { return accounts_[account]; }
  PerSymbol& state(Account account, Symbol symbol) {
    return totals(account).symbols[symbol - 1];
  }
  static bool valid_symbol(Symbol s) { return s && s <= kMaxSymbol; }
  static bool valid_price(Price p) { return p >= 1 && p <= kMaxPrice; }

  // Would the account stay within its limits with these extra amounts on top
  // of what it already reserves? All sums are checked for overflow.
  bool fits(Account account, Symbol symbol, std::uint64_t notional, std::uint64_t buy,
            std::uint64_t sell) {
    const auto& l = limits(account);
    auto& t = totals(account);
    const auto& s = t.symbols[symbol - 1];
    std::uint64_t open = 0, long_side = 0, short_side = 0;
    if (__builtin_add_overflow(t.notional, notional, &open) || open > l.max_open_notional)
      return false;
    if (__builtin_add_overflow(s.buy, buy, &long_side) ||
        __builtin_add_overflow(s.sell, sell, &short_side))
      return false;
    // Worst cases: every open buy fills, or every open sell fills.
    return within(s.position, false, long_side, l.max_position) &&
           within(s.position, true, short_side, l.max_position);
  }
  // Exact (no wrapping) test of `add - position` (negate) or `position + add`
  // against `limit`.
  static bool within(std::int64_t position, bool negate, std::uint64_t add,
                     std::uint64_t limit) {
    // |position| as unsigned, safe for INT64_MIN.
    const auto magnitude = position < 0 ? ~static_cast<std::uint64_t>(position) + 1
                                        : static_cast<std::uint64_t>(position);
    const bool adds = (position >= 0) != negate;  // Does the base push the same way?
    if (adds) {
      std::uint64_t sum = 0;
      return !__builtin_add_overflow(add, magnitude, &sum) && sum <= limit;
    }
    return add <= magnitude || add - magnitude <= limit;
  }
  void change(const Reservation& o, std::int64_t notional, std::int64_t buy, std::int64_t sell) {
    auto& t = totals(o.account);
    t.notional += static_cast<std::uint64_t>(notional);
    auto& s = t.symbols[o.symbol - 1];
    s.buy += static_cast<std::uint64_t>(buy);
    s.sell += static_cast<std::uint64_t>(sell);
  }
  std::optional<Reason> add(const NewOrder& n, Hold& hold, bool enforce) {
    if (!valid_symbol(n.symbol) || !n.qty || n.side > Side::Sell ||
        n.type > OrderType::Market || (n.type == OrderType::Limit && !valid_price(n.price)))
      return std::nullopt;
    const std::uint64_t price = n.type == OrderType::Market ? kMaxPrice : n.price;
    // At most 2^16 x 2^32: no overflow.
    const auto notional = price * n.qty;
    const std::uint64_t buy = n.side == Side::Buy ? n.qty : 0, sell = n.qty - buy;
    if (enforce) {
      const auto& l = limits(n.account);
      if (n.qty > l.max_order_qty || notional > l.max_order_notional ||
          !fits(n.account, n.symbol, notional, buy, sell))
        return Reason::Risk;
    }
    const Reservation o{n.account, n.symbol, n.side, price, n.qty};
    change(o, static_cast<std::int64_t>(notional), static_cast<std::int64_t>(buy),
           static_cast<std::int64_t>(sell));
    if (orders_.emplace(n.id, o).second) {
      hold.inserted = true;
    } else {
      // The ID is still live here, but an earlier request in the batch may
      // free it before this one runs. Hold the amounts and register the
      // order only if the engine accepts it.
      hold = {false, true, n.account, n.symbol, notional, buy, sell};
    }
    return std::nullopt;
  }
  // Holds the increase, if any, from the order's reservation now to the one
  // it would have after the modification.
  std::optional<Reason> modify(const ModifyOrder& m, Hold& hold, bool enforce) {
    auto it = orders_.find(m.id);
    if (it == orders_.end() || !m.qty || !valid_price(m.price)) return std::nullopt;
    const auto& o = it->second;
    if (o.account != m.account || o.symbol != m.symbol) return std::nullopt;
    const auto before = o.price * o.qty;
    const auto after = static_cast<std::uint64_t>(m.price) * m.qty;
    const std::uint64_t more = m.qty > o.qty ? m.qty - o.qty : 0;
    Hold h{false,
           false,
           o.account,
           o.symbol,
           after > before ? after - before : 0,
           o.side == Side::Buy ? more : 0,
           o.side == Side::Sell ? more : 0};
    if (enforce) {
      const auto& l = limits(m.account);
      if (m.qty > l.max_order_qty || after > l.max_order_notional ||
          !fits(m.account, m.symbol, h.notional, h.buy, h.sell))
        return Reason::Risk;
    }
    change(o, static_cast<std::int64_t>(h.notional), static_cast<std::int64_t>(h.buy),
           static_cast<std::int64_t>(h.sell));
    hold = h;
    return std::nullopt;
  }
  void reprice(Reservation& o, Price price, Quantity qty) {
    const auto before = o.price * o.qty;
    const auto after = static_cast<std::uint64_t>(price) * qty;
    const auto delta = static_cast<std::int64_t>(qty) - static_cast<std::int64_t>(o.qty);
    change(o, static_cast<std::int64_t>(after - before), o.side == Side::Buy ? delta : 0,
           o.side == Side::Sell ? delta : 0);
    o.price = static_cast<std::uint64_t>(price);
    o.qty = qty;
  }
  void fill(OrderId id, Quantity qty) {
    auto it = orders_.find(id);
    if (it == orders_.end()) return;
    auto& o = it->second;
    const auto units = static_cast<std::int64_t>(qty);
    change(o, -static_cast<std::int64_t>(o.price * qty), o.side == Side::Buy ? -units : 0,
           o.side == Side::Sell ? -units : 0);
    state(o.account, o.symbol).position += o.side == Side::Buy ? units : -units;
    o.qty -= qty;
    if (!o.qty) orders_.erase(it);
  }
  void remove(OrderId id) {
    auto it = orders_.find(id);
    if (it == orders_.end()) return;
    const auto& o = it->second;
    const auto units = static_cast<std::int64_t>(o.qty);
    change(o, -static_cast<std::int64_t>(o.price * o.qty), o.side == Side::Buy ? -units : 0,
           o.side == Side::Sell ? -units : 0);
    orders_.erase(it);
  }

  RiskLimits default_{};
  std::unordered_map<Account, RiskLimits> limits_;
  std::unordered_map<OrderId, Reservation> orders_;
  std::unordered_map<Account, Totals> accounts_;
};
}  // namespace ome::risk
