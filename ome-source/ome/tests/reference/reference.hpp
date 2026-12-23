#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "ome/contracts/types.hpp"

namespace ome::reference {

// Arrival order is vector order. Every lookup (including best price) scans
// the vector. This deliberately shares no indexing or matching code with core.
// Each entry keeps the total open (`order.qty`) and the visible part
// (`shown`); they differ only for icebergs.
class Book {
 public:
  explicit Book(RecordingSink& sink, std::size_t capacity)
      : sink_(sink), capacity_(capacity) {}

  void process(const Request& r) {
    std::visit([this](auto req) { apply(req); }, r);
  }
  [[nodiscard]] const std::vector<RestingOrder>& snapshot() const { return orders_; }
  void set_allocation(Symbol symbol, Allocation policy) { policies_.at(symbol) = policy; }

 private:
  using Iterator = std::vector<RestingOrder>::iterator;
  Iterator by_id(OrderId id) {
    return std::find_if(orders_.begin(), orders_.end(),
                        [&](auto& o) { return o.order.id == id; });
  }
  static bool better(Side side, Price a, Price b) { return side == Side::Buy ? a > b : a < b; }

  // At market or at a crossing limit. Equal prices keep the first arrival.
  Iterator maker(const NewOrder& n) {
    auto best = orders_.end();
    for (auto it = orders_.begin(); it != orders_.end(); ++it) {
      const auto& o = it->order;
      if (o.symbol != n.symbol || o.side == n.side) continue;
      if (n.type == OrderType::Limit && better(n.side, o.price, n.price)) continue;
      if (best == orders_.end() || better(o.side, o.price, best->order.price)) best = it;
    }
    return best;
  }

  void update(NewOrder changed) {
    BookUpdate event{changed.symbol, changed.side, changed.price, 0, 0, 0};
    for (const auto& [o, shown] : orders_) {
      if (o.symbol != changed.symbol || o.side != changed.side) continue;
      if (o.price == changed.price) event.total += shown;
      if (event.best == 0 || better(o.side, o.price, event.best)) {
        event.best = o.price;
        event.best_total = 0;
      }
      if (event.best == o.price) event.best_total += shown;
    }
    sink_.on(event);
  }
  void remove(Iterator it) {
    const auto old = it->order;
    orders_.erase(it);
    update(old);
  }
  // After a fill: drop an exhausted maker, refresh an emptied iceberg slice at
  // the back of the queue, or just report the smaller level.
  void settle(Iterator it) {
    if (it->order.qty == 0) {
      remove(it);
    } else if (it->shown == 0) {
      auto next = *it;
      next.shown = std::min(next.order.display, next.order.qty);
      orders_.erase(it);
      orders_.push_back(next);
      update(next.order);
    } else {
      update(it->order);
    }
  }

  // Pro-rata or split sharing of one price level. Returns false when
  // CancelNewest stops the taker. Every quantity is recomputed from the
  // vector; nothing is shared with the engine's allocation code.
  bool share(NewOrder& n, Price price) {
    auto level = [&] {
      std::vector<OrderId> ids;
      for (const auto& [o, shown] : orders_)
        if (o.symbol == n.symbol && o.side != n.side && o.price == price) ids.push_back(o.id);
      return ids;
    };
    if (n.stp != Stp::None) {
      for (auto id : level()) {
        auto it = by_id(id);
        if (it->order.account != n.account) continue;
        if (n.stp == Stp::CancelNewest) {
          sink_.on(Cancelled{n.id, n.symbol, n.qty, Reason::SelfTrade});
          return false;
        }
        sink_.on(Cancelled{id, n.symbol, it->order.qty, Reason::SelfTrade});
        remove(it);
      }
    }
    const auto ids = level();
    std::vector<std::uint64_t> visible, give(ids.size(), 0);
    std::uint64_t total = 0;
    for (auto id : ids) {
      visible.push_back(by_id(id)->shown);
      total += visible.back();
    }
    const auto policy = policies_.at(n.symbol);
    const std::uint64_t executed = std::min<std::uint64_t>(n.qty, total);
    std::uint64_t first = 0;
    if (policy.kind == Allocation::Kind::Split) first = executed * policy.fifo_percent / 100;
    for (std::size_t i = 0, left = first; i < ids.size() && left; ++i) {
      give[i] = std::min<std::uint64_t>(left, visible[i]);
      left -= give[i];
    }
    const auto rest = executed - first;
    std::uint64_t base = 0, handed = 0;
    for (std::size_t i = 0; i < ids.size(); ++i) base += visible[i] - give[i];
    std::vector<std::uint64_t> share(ids.size(), 0);
    for (std::size_t i = 0; i < ids.size() && rest; ++i) {
      share[i] = rest * (visible[i] - give[i]) / base;
      handed += share[i];
    }
    for (std::size_t i = 0, extra = rest - handed; i < ids.size() && extra; ++i) {
      if (give[i] + share[i] < visible[i]) {
        ++share[i];
        --extra;
      }
    }
    for (std::size_t i = 0; i < ids.size(); ++i) {
      const auto qty = static_cast<Quantity>(give[i] + share[i]);
      if (!qty) continue;
      auto it = by_id(ids[i]);
      sink_.on(Fill{ids[i], n.id, n.symbol, price, qty});
      n.qty -= qty;
      it->shown -= qty;
      it->order.qty -= qty;
      settle(it);
    }
    return true;
  }

  void match(NewOrder n) {
    while (n.qty > 0) {
      auto it = maker(n);
      if (it == orders_.end()) break;
      if (policies_.at(n.symbol).kind != Allocation::Kind::Fifo) {
        if (!share(n, it->order.price)) return;
        continue;
      }
      auto& m = it->order;
      if (m.account == n.account && n.stp != Stp::None) {
        if (n.stp == Stp::CancelNewest) {
          sink_.on(Cancelled{n.id, n.symbol, n.qty, Reason::SelfTrade});
          return;
        }
        sink_.on(Cancelled{m.id, m.symbol, m.qty, Reason::SelfTrade});
        remove(it);
        continue;
      }
      const auto qty = std::min(it->shown, n.qty);
      sink_.on(Fill{m.id, n.id, n.symbol, m.price, qty});
      n.qty -= qty;
      it->shown -= qty;
      m.qty -= qty;
      settle(it);
    }
    if (n.qty == 0) return;
    if (n.type == OrderType::Limit && n.tif == TimeInForce::GTC) {
      orders_.push_back({n, n.display ? std::min(n.display, n.qty) : n.qty});
      update(n);
    } else
      sink_.on(Cancelled{n.id, n.symbol, n.qty, Reason::Unfilled});
  }

  // Simulate the exact walk against a disposable copy, then inspect the
  // taker's fills. This also handles a self order part way through a sweep.
  bool can_fill(const NewOrder& n) const {
    RecordingSink probe;
    Book copy(probe, capacity_);
    copy.orders_ = orders_;
    copy.policies_ = policies_;
    copy.match(n);
    Quantity qty = 0;
    for (auto& e : probe.events)
      if (auto* f = std::get_if<Fill>(&e)) qty += f->qty;
    return qty == n.qty;
  }

  template <class R>
  static bool invalid(const R& r) {
    return !r.id || !r.symbol || r.symbol > kMaxSymbol;
  }
  static bool bad_limit(Price price, Quantity qty) {
    return price <= 0 || price > kMaxPrice || !qty;
  }
  void apply(NewOrder n) {
    if (invalid(n) || !n.qty || !valid_iceberg(n) || n.side > Side::Sell ||
        n.type > OrderType::Market || n.tif > TimeInForce::FOK || n.stp > Stp::CancelOldest ||
        (n.type == OrderType::Limit && bad_limit(n.price, n.qty))) {
      sink_.on(Rejected{n.id, n.symbol, Reason::Invalid});
    } else if (by_id(n.id) != orders_.end()) {
      sink_.on(Rejected{n.id, n.symbol, Reason::Duplicate});
    } else if (orders_.size() == capacity_) {
      sink_.on(Rejected{n.id, n.symbol, Reason::Capacity});
    } else if (n.tif == TimeInForce::FOK && !can_fill(n)) {
      sink_.on(Rejected{n.id, n.symbol, Reason::Unfilled});
    } else {
      sink_.on(Accepted{n.id, n.symbol});
      match(n);
    }
  }
  template <class R>
  Iterator lookup(const R& r) {
    auto it = by_id(r.id);
    if (invalid(r))
      sink_.on(Rejected{r.id, r.symbol, Reason::Invalid});
    else if (it == orders_.end() || it->order.symbol != r.symbol)
      sink_.on(Rejected{r.id, r.symbol, Reason::Unknown});
    else if (it->order.account != r.account)
      sink_.on(Rejected{r.id, r.symbol, Reason::Unauthorized});
    else
      return it;
    return orders_.end();
  }
  void apply(CancelOrder c) {
    auto it = lookup(c);
    if (it == orders_.end()) return;
    sink_.on(Cancelled{c.id, c.symbol, it->order.qty, Reason::User});
    remove(it);
  }
  void apply(ModifyOrder m) {
    if (bad_limit(m.price, m.qty)) {
      sink_.on(Rejected{m.id, m.symbol, Reason::Invalid});
      return;
    }
    auto it = lookup(m);
    if (it == orders_.end()) return;
    auto next = it->order;
    next.qty = m.qty;
    if (!valid_iceberg(next)) {
      sink_.on(Rejected{m.id, m.symbol, Reason::Invalid});
      return;
    }
    sink_.on(Modified{m.id, m.symbol, m.price, m.qty});
    auto& o = it->order;
    if (m.price == o.price && m.qty <= o.qty) {
      // Hidden quantity goes first, so the visible slice shrinks only once
      // the cut exceeds the reserve.
      const auto hidden = o.qty - it->shown;
      const auto cut = o.qty - m.qty;
      if (cut > hidden) it->shown -= cut - hidden;
      o.qty = m.qty;
      update(o);
    } else {
      auto n = o;
      remove(it);
      n.qty = m.qty;
      n.price = m.price;
      match(n);
    }
  }
  RecordingSink& sink_;
  std::size_t capacity_;
  std::vector<RestingOrder> orders_;
  std::array<Allocation, kMaxSymbol + 1> policies_{};
};

}  // namespace ome::reference
