#pragma once
#include <optional>
#include <span>

#include "ome/core/order_book.hpp"

namespace ome {
template <EventSink Sink, bool Optimized = true>
class MatchingEngine {
  using Levels = std::conditional_t<Optimized, detail::FlatLevels, detail::TreeLevels>;
  using Orders = std::conditional_t<Optimized, detail::FlatOrders, detail::TreeOrders>;
  using Order = detail::Order;
  struct Book {
    Levels bids, asks;
  };
  static constexpr unsigned end = 65536;

 public:
  explicit MatchingEngine(Sink& sink, std::size_t capacity = 65536)
      : sink_(sink),
        capacity_(capacity),
        orders_(capacity),
        books_(std::make_unique<Book[]>(kMaxSymbol)) {}
  void process(const Request& r) {
    std::visit([this](const auto& req) { this->apply(req); }, r);
  }
  void process(std::span<const Request> batch) {
    for (const auto& r : batch) process(r);
  }
  [[nodiscard]] std::optional<NewOrder> find(OrderId id) const {
    if (auto* n = orders_.lookup(id)) return n->data;
    return std::nullopt;
  }
  [[nodiscard]] std::size_t size() const { return orders_.size(); }
  [[nodiscard]] std::vector<NewOrder> snapshot() const {
    std::vector<const Order*> live;
    live.reserve(size());
    visit_levels([&](Symbol, Side, Price, const auto& level) {
      for (auto* n = level.head; n; n = n->next) live.push_back(n);
    });
    std::sort(live.begin(), live.end(), [](auto* a, auto* b) { return a->seq < b->seq; });
    std::vector<NewOrder> out;
    out.reserve(size());
    for (auto* n : live) out.push_back(n->data);
    return out;
  }
  [[nodiscard]] bool valid() const {
    for (Symbol s = 1; s <= kMaxSymbol; ++s) {
      const auto& book = books_[s - 1];
      if (book.bids.first() != end && book.asks.first() != end &&
          detail::price_of(Side::Buy, book.bids.first()) >= book.asks.first())
        return false;
    }
    std::size_t count = 0;
    bool ok = true;
    visit_levels([&](Symbol symbol, Side side, Price p, const auto& level) {
      const Order* prev = nullptr;
      std::uint64_t total = 0;
      for (auto* n = level.head; n; n = n->next) {
        const auto& d = n->data;
        if (++count > size() || !d.qty || d.symbol != symbol || d.side != side ||
            d.price != p || orders_.lookup(d.id) != n || n->prev != prev ||
            (prev && prev->seq >= n->seq)) {
          ok = false;
          return;
        }
        total += d.qty;
        prev = n;
      }
      if (!total || level.total != total || level.tail != prev) ok = false;
    });
    return ok && count == size();
  }

 private:
  template <class Fn>
  void visit_levels(Fn visit) const {
    for (Symbol s = 1; s <= kMaxSymbol; ++s)
      for (Side side : {Side::Buy, Side::Sell}) {
        const auto& levels = side == Side::Buy ? books_[s - 1].bids : books_[s - 1].asks;
        for (unsigned r = levels.first(); r != end; r = levels.first(r + 1))
          visit(s, side, detail::price_of(side, r), levels.at(r));
      }
  }
  Levels& levels_for(Symbol s, Side side) {
    auto& b = books_[s - 1];
    return side == Side::Buy ? b.bids : b.asks;
  }
  void publish(const NewOrder& d, const Levels& levels, std::uint64_t total) {
    auto best = levels.first();
    sink_.on(BookUpdate{d.symbol, d.side, d.price, total,
                        best == end ? 0 : detail::price_of(d.side, best),
                        best == end ? 0 : levels.at(best).total});
  }
  void subtract(Order* n, Quantity qty) {
    auto& d = n->data;
    auto& levels = levels_for(d.symbol, d.side);
    auto r = detail::rank_of(d.side, d.price);
    auto& level = levels.touch(r);
    if (qty < d.qty) {
      d.qty -= qty;
      level.total -= qty;
      publish(d, levels, level.total);
    } else {
      const auto old = d;
      level.remove(n);
      const auto total = level.total;
      if (!total) levels.erase(r);
      orders_.erase(n);
      publish(old, levels, total);
    }
  }
  void cancel(Order* n, Reason why) {
    const auto& d = n->data;
    sink_.on(Cancelled{d.id, d.symbol, d.qty, why});
    subtract(n, d.qty);
  }
  static unsigned worst_rank(const NewOrder& n) {
    return n.type == OrderType::Market ? end - 1
                                       : detail::rank_of(detail::opposite(n.side), n.price);
  }
  // A failed FOK must also leave any potentially self-crossing makers intact.
  bool fillable(const NewOrder& n) {
    auto& levels = levels_for(n.symbol, detail::opposite(n.side));
    auto remaining = n.qty;
    for (auto r = levels.first(); r <= worst_rank(n); r = levels.first(r + 1)) {
      const auto& level = levels.at(r);
      if (n.stp == Stp::None) {
        if (level.total >= remaining) return true;
        remaining -= static_cast<Quantity>(level.total);
        continue;
      }
      for (auto* node = level.head; node; node = node->next) {
        const auto& maker = node->data;
        if (maker.account == n.account) {
          if (n.stp == Stp::CancelNewest) return false;
        } else {
          if (maker.qty >= remaining) return true;
          remaining -= maker.qty;
        }
      }
    }
    return false;
  }
  void match(NewOrder n) {
    auto& others = levels_for(n.symbol, detail::opposite(n.side));
    const auto limit = worst_rank(n);
    while (n.qty && others.first() <= limit) {
      auto* node = others.at(others.first()).head;
      const auto& maker = node->data;
      if (n.stp != Stp::None && maker.account == n.account) {
        if (n.stp == Stp::CancelNewest) {
          sink_.on(Cancelled{n.id, n.symbol, n.qty, Reason::SelfTrade});
          return;
        }
        cancel(node, Reason::SelfTrade);
        continue;
      }
      const auto traded = std::min(maker.qty, n.qty);
      sink_.on(Fill{maker.id, n.id, n.symbol, maker.price, traded});
      n.qty -= traded;
      subtract(node, traded);
    }
    if (!n.qty) return;
    if (n.type == OrderType::Limit && n.tif == TimeInForce::GTC) {
      auto& levels = levels_for(n.symbol, n.side);
      auto& level = levels.touch(detail::rank_of(n.side, n.price));
      level.append(orders_.add(n, ++sequence_));
      publish(n, levels, level.total);
    } else
      sink_.on(Cancelled{n.id, n.symbol, n.qty, Reason::Unfilled});
  }
  template <class R>
  static bool valid_key(const R& r) {
    return r.id && r.symbol && r.symbol <= kMaxSymbol;
  }
  template <class R>
  void reject(const R& r, Reason why) {
    sink_.on(Rejected{r.id, r.symbol, why});
  }
  void apply(const NewOrder& n) {
    if (!valid_key(n) || !n.qty || n.side > Side::Sell || n.type > OrderType::Market ||
        n.tif > TimeInForce::FOK || n.stp > Stp::CancelOldest ||
        (n.type == OrderType::Limit && (n.price < 1 || n.price > kMaxPrice)))
      return reject(n, Reason::Invalid);
    if (orders_.lookup(n.id)) return reject(n, Reason::Duplicate);
    if (size() >= capacity_) return reject(n, Reason::Capacity);
    if (n.tif == TimeInForce::FOK && !fillable(n)) return reject(n, Reason::Unfilled);
    sink_.on(Accepted{n.id, n.symbol});
    match(n);
  }
  template <class R>
  Order* owned(const R& r) {
    auto* node = orders_.lookup(r.id);
    if (!valid_key(r))
      reject(r, Reason::Invalid);
    else if (!node || node->data.symbol != r.symbol)
      reject(r, Reason::Unknown);
    else if (node->data.account != r.account)
      reject(r, Reason::Unauthorized);
    else
      return node;
    return nullptr;
  }
  void apply(const CancelOrder& c) {
    if (auto* node = owned(c)) cancel(node, Reason::User);
  }
  void apply(const ModifyOrder& m) {
    if (!m.qty || m.price < 1 || m.price > kMaxPrice) return reject(m, Reason::Invalid);
    auto* node = owned(m);
    if (!node) return;
    sink_.on(Modified{m.id, m.symbol, m.price, m.qty});
    auto d = node->data;
    if (m.price == d.price && m.qty <= d.qty)
      subtract(node, d.qty - m.qty);
    else {
      subtract(node, d.qty);
      d.price = m.price;
      d.qty = m.qty;
      match(d);
    }
  }
  Sink& sink_;
  std::size_t capacity_;
  Orders orders_;
  std::unique_ptr<Book[]> books_;
  std::uint64_t sequence_ = 0;
};
}  // namespace ome
