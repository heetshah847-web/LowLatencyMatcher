#pragma once
#include <array>
#include <optional>
#include <span>
#include <vector>

#include "ome/core/order_book.hpp"

namespace ome {
template <EventSink Sink, bool Optimized = true>
class MatchingEngine {
  using Levels = std::conditional_t<Optimized, detail::FlatLevels, detail::TreeLevels>;
  using Orders = std::conditional_t<Optimized, detail::FlatOrders, detail::TreeOrders>;
  using Order = detail::Order;
  using PriceLevel = detail::PriceLevel;
  struct Book {
    Levels bids, asks;
    // Resting orders with a display, per side. While zero, FOK checks can
    // trust level totals because nothing is hidden behind them.
    std::array<std::uint32_t, 2> icebergs{};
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
  // The order as submitted, with qty reduced to the total still open.
  [[nodiscard]] std::optional<NewOrder> find(OrderId id) const {
    if (auto* n = orders_.lookup(id)) return with_reserve(n);
    return std::nullopt;
  }
  [[nodiscard]] std::size_t size() const { return orders_.size(); }
  // Configuration, not state: set before submitting orders for the symbol.
  bool set_allocation(Symbol symbol, Allocation policy) {
    if (!symbol || symbol > kMaxSymbol || !valid_allocation(policy)) return false;
    allocation_[symbol - 1] = policy;
    return true;
  }
  [[nodiscard]] Allocation allocation(Symbol symbol) const {
    return allocation_.at(symbol - 1);
  }
  [[nodiscard]] Phase phase(Symbol symbol) const { return phase_.at(symbol - 1); }
  // Starts a call phase: limit orders rest without matching, so the book may
  // cross, until uncross(). Market, IOC and FOK orders are rejected meanwhile.
  // Emits PhaseChanged. The request form is SetPhase{symbol, Auction}.
  bool start_auction(Symbol symbol) {
    if (!symbol || symbol > kMaxSymbol || phase_[symbol - 1] != Phase::Continuous)
      return false;
    phase_[symbol - 1] = Phase::Auction;
    sink_.on(PhaseChanged{symbol, Phase::Auction, 0, 0, 0});
    return true;
  }
  // Executes the call phase at a single price (see indicative()) and returns
  // the symbol to continuous trading. `reference` is 0 for none. Emits
  // PhaseChanged with the result, then the fills. The request form is
  // SetPhase{symbol, Continuous, reference}.
  std::optional<Clearing> uncross(Symbol symbol, Price reference) {
    if (!symbol || symbol > kMaxSymbol || phase_[symbol - 1] != Phase::Auction ||
        reference < 0 || reference > kMaxPrice)
      return std::nullopt;
    const auto result = indicative(symbol, reference);
    sink_.on(
        PhaseChanged{symbol, Phase::Continuous, result.price, result.volume, result.imbalance});
    cross(symbol, result);
    phase_[symbol - 1] = Phase::Continuous;
    return result;
  }
  // The price uncross() would choose now; changes nothing. Hidden iceberg
  // quantity counts. Only prices between the best ask and the best bid can
  // execute, and over that range each side's eligible quantity is a step
  // function, so the candidates are each level price, the tick just past it,
  // and the reference clamped into the range.
  [[nodiscard]] Clearing indicative(Symbol symbol, Price reference) const {
    if (!symbol || symbol > kMaxSymbol) return {};
    const auto& book = books_[symbol - 1];
    if (book.bids.first() == end || book.asks.first() == end) return {};
    const auto high = detail::price_of(Side::Buy, book.bids.first());
    const auto low = detail::price_of(Side::Sell, book.asks.first());
    if (high < low) return {};
    // (price, running total) from the best price inwards.
    using Steps = std::vector<std::pair<Price, std::uint64_t>>;
    // A level total counts only visible quantity, so walk the orders only
    // on a side that has icebergs.
    auto collect = [&](const Levels& levels, Side side, Price stop) {
      Steps out;
      std::uint64_t total = 0;
      const bool hidden = book.icebergs[index(side)] != 0;
      for (unsigned r = levels.first(); r != end; r = levels.first(r + 1)) {
        const auto p = detail::price_of(side, r);
        if (side == Side::Buy ? p < stop : p > stop) break;
        const auto& level = levels.at(r);
        if (!hidden) {
          total += level.total;
        } else {
          for (auto* n = level.head; n; n = n->next)
            total += n->data.qty + orders_.reserve_of(n);
        }
        out.emplace_back(p, total);
      }
      return out;
    };
    const auto bids = collect(book.bids, Side::Buy, low);
    const auto asks = collect(book.asks, Side::Sell, high);
    auto eligible = [](const Steps& steps, auto reaches) -> std::uint64_t {
      auto it = std::partition_point(steps.begin(), steps.end(), reaches);
      return it == steps.begin() ? 0 : std::prev(it)->second;
    };
    std::vector<Price> candidates{std::clamp(reference, low, high)};
    for (const auto& [p, total] : bids) {
      candidates.push_back(p);
      if (p < high) candidates.push_back(p + 1);
    }
    for (const auto& [p, total] : asks) {
      candidates.push_back(p);
      if (p > low) candidates.push_back(p - 1);
    }
    Clearing best{};
    std::uint64_t best_gap = 0;
    Price best_distance = 0;
    for (const auto p : candidates) {
      const auto buy = eligible(bids, [p](const auto& s) { return s.first >= p; });
      const auto sell = eligible(asks, [p](const auto& s) { return s.first <= p; });
      const auto volume = std::min(buy, sell);
      const auto gap = buy > sell ? buy - sell : sell - buy;
      const auto distance = p > reference ? p - reference : reference - p;
      if (best.price &&
          (volume < best.volume || (volume == best.volume && gap > best_gap) ||
           (volume == best.volume && gap == best_gap &&
            (distance > best_distance || (distance == best_distance && p >= best.price)))))
        continue;
      best = {p, volume, static_cast<std::int64_t>(buy) - static_cast<std::int64_t>(sell)};
      best_gap = gap;
      best_distance = distance;
    }
    return best;
  }
  // Resting orders in priority-acquisition order, with visible quantities.
  [[nodiscard]] std::vector<RestingOrder> snapshot() const {
    std::vector<const Order*> live;
    live.reserve(size());
    visit_levels([&](Symbol, Side, Price, const auto& level) {
      for (auto* n = level.head; n; n = n->next) live.push_back(n);
    });
    std::sort(live.begin(), live.end(), [](auto* a, auto* b) { return a->seq < b->seq; });
    std::vector<RestingOrder> out;
    out.reserve(size());
    for (auto* n : live) out.push_back({with_reserve(n), n->data.qty});
    return out;
  }
  // Recovery only: appends a snapshot record to the back of its level without
  // matching or emitting events. Returns false and changes nothing if the
  // record is malformed, a duplicate, over capacity or would cross the book.
  bool restore(const RestingOrder& r) {
    const auto& d = r.order;
    if (!valid_key(d) || d.side > Side::Sell || d.type != OrderType::Limit ||
        d.tif != TimeInForce::GTC || d.stp > Stp::CancelOldest || d.price < 1 ||
        d.price > kMaxPrice || !r.shown || r.shown > d.qty || !valid_iceberg(d) ||
        (d.display ? r.shown > d.display : r.shown != d.qty))
      return false;
    if (orders_.lookup(d.id) || size() >= capacity_) return false;
    const auto other = detail::opposite(d.side);
    if (phase_[d.symbol - 1] == Phase::Continuous &&
        levels_for(d.symbol, other).first() <= detail::rank_of(other, d.price))
      return false;
    rest(d, r.shown);
    return true;
  }
  [[nodiscard]] bool valid() const {
    for (Symbol s = 1; s <= kMaxSymbol; ++s) {
      const auto& book = books_[s - 1];
      if (phase_[s - 1] == Phase::Continuous && book.bids.first() != end &&
          book.asks.first() != end &&
          detail::price_of(Side::Buy, book.bids.first()) >= book.asks.first())
        return false;
    }
    std::size_t count = 0;
    std::array<std::array<std::uint32_t, 2>, kMaxSymbol> icebergs{};
    bool ok = true;
    visit_levels([&](Symbol symbol, Side side, Price p, const auto& level) {
      const Order* prev = nullptr;
      std::uint64_t total = 0;
      for (auto* n = level.head; n; n = n->next) {
        const auto& d = n->data;
        if (++count > size() || !d.qty || d.symbol != symbol || d.side != side ||
            d.price != p || orders_.lookup(d.id) != n || n->prev != prev ||
            (prev && prev->seq >= n->seq) || (d.display && d.qty > d.display)) {
          ok = false;
          return;
        }
        if (d.display) ++icebergs[symbol - 1][index(side)];
        total += d.qty;
        prev = n;
      }
      if (!total || level.total != total || level.tail != prev) ok = false;
    });
    for (Symbol s = 1; s <= kMaxSymbol; ++s)
      if (icebergs[s - 1] != books_[s - 1].icebergs) ok = false;
    return ok && count == size();
  }

 private:
  static constexpr std::size_t index(Side side) { return side == Side::Buy ? 0 : 1; }
  [[nodiscard]] NewOrder with_reserve(const Order* n) const {
    auto d = n->data;
    d.qty += orders_.reserve_of(n);
    return d;
  }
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
  // `d.qty` is the total; `shown` of it becomes visible at the back of the level.
  PriceLevel& rest(NewOrder d, Quantity shown) {
    const auto hidden = d.qty - shown;
    d.qty = shown;
    auto& level = levels_for(d.symbol, d.side).touch(detail::rank_of(d.side, d.price));
    auto* node = orders_.add(d, ++sequence_);
    if (d.display) {
      orders_.reserve(node) = hidden;
      ++books_[d.symbol - 1].icebergs[index(d.side)];
    }
    level.append(node);
    return level;
  }
  // Removes `qty` visible units. A fill (`refill`) that empties an iceberg's
  // slice shows the next slice at the back of the queue instead of removing it.
  void subtract(Order* n, Quantity qty, bool refill = false) {
    auto& d = n->data;
    auto& levels = levels_for(d.symbol, d.side);
    auto r = detail::rank_of(d.side, d.price);
    auto& level = levels.touch(r);
    if (qty < d.qty) {
      d.qty -= qty;
      level.total -= qty;
      publish(d, levels, level.total);
    } else if (refill && d.display && orders_.reserve_of(n)) [[unlikely]] {
      refresh(n, level, levels);
    } else {
      const auto old = d;
      level.remove(n);
      const auto total = level.total;
      if (!total) levels.erase(r);
      if (old.display) --books_[old.symbol - 1].icebergs[index(old.side)];
      orders_.erase(n);
      publish(old, levels, total);
    }
  }
  // Kept out of line so the common subtract() stays small enough to inline.
  [[gnu::noinline]] void refresh(Order* n, PriceLevel& level, const Levels& levels) {
    auto& d = n->data;
    level.remove(n);
    auto& hidden = orders_.reserve(n);
    d.qty = std::min(d.display, hidden);
    hidden -= d.qty;
    n->seq = ++sequence_;
    n->next = nullptr;
    level.append(n);
    publish(d, levels, level.total);
  }
  void cancel(Order* n, Reason why) {
    const auto& d = n->data;
    sink_.on(Cancelled{d.id, d.symbol, d.qty + orders_.reserve_of(n), why});
    subtract(n, d.qty);
  }
  static unsigned worst_rank(const NewOrder& n) {
    return n.type == OrderType::Market ? end - 1
                                       : detail::rank_of(detail::opposite(n.side), n.price);
  }

  enum class Walk { Filled, Stopped, Exhausted };
  struct Slice {
    Quantity shown, hidden, peak;
    bool own;
  };
  // Replays match() over one level that holds icebergs, with self-trade
  // prevention on: each emptied slice refreshes at the back of the queue, so
  // the order in which a self order is reached depends on the rotation.
  Walk walk(const PriceLevel& level, const NewOrder& n, Quantity& remaining) {
    if (scratch_.capacity() < capacity_) scratch_.reserve(capacity_);
    scratch_.clear();
    for (auto* node = level.head; node; node = node->next)
      scratch_.push_back({node->data.qty, orders_.reserve_of(node), node->data.display,
                          node->data.account == n.account});
    const auto slots = scratch_.size();
    for (std::size_t head = 0, count = slots; count;) {
      auto s = scratch_[head];
      head = (head + 1) % slots;
      --count;
      if (s.own) {
        if (n.stp == Stp::CancelNewest) return Walk::Stopped;
        continue;  // CancelOldest removes the whole maker, reserve included.
      }
      if (s.shown >= remaining) return Walk::Filled;
      remaining -= s.shown;
      if (s.hidden) {
        s.shown = std::min(s.peak, s.hidden);
        s.hidden -= s.shown;
        scratch_[(head + count) % slots] = s;
        ++count;
      }
    }
    return Walk::Exhausted;
  }
  // A failed FOK must also leave any potentially self-crossing makers intact.
  bool fillable(const NewOrder& n) {
    const auto side = detail::opposite(n.side);
    auto& levels = levels_for(n.symbol, side);
    const bool hidden = books_[n.symbol - 1].icebergs[index(side)] != 0;
    const bool fifo = allocation_[n.symbol - 1].kind == Allocation::Kind::Fifo;
    auto remaining = n.qty;
    for (auto r = levels.first(); r <= worst_rank(n); r = levels.first(r + 1)) {
      const auto& level = levels.at(r);
      if (!fifo) {
        // Sharing repeats until the taker is done or the level is empty, so
        // every non-own unit (hidden included) is executable; an own order
        // under CancelNewest stops the taker before this price.
        std::uint64_t executable = 0;
        for (auto* node = level.head; node; node = node->next) {
          if (n.stp != Stp::None && node->data.account == n.account) {
            if (n.stp == Stp::CancelNewest) return false;
            continue;
          }
          executable += node->data.qty + orders_.reserve_of(node);
        }
        if (executable >= remaining) return true;
        remaining -= static_cast<Quantity>(executable);
      } else if (n.stp == Stp::None && !hidden) {
        if (level.total >= remaining) return true;
        remaining -= static_cast<Quantity>(level.total);
      } else if (n.stp == Stp::None) {
        for (auto* node = level.head; node; node = node->next) {
          const auto qty = node->data.qty + orders_.reserve_of(node);
          if (qty >= remaining) return true;
          remaining -= qty;
        }
      } else if (hidden) {
        const auto result = walk(level, n, remaining);
        if (result != Walk::Exhausted) return result == Walk::Filled;
      } else {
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
    }
    return false;
  }
  struct Share {
    Order* node;
    std::uint64_t visible, give;
  };
  // Pro-rata or split allocation of one price level (see Allocation). Returns
  // false if CancelNewest stopped the taker. After cancelling own orders it
  // returns true without trading, so match() re-reads the level.
  [[gnu::noinline]] bool share(NewOrder& n, const PriceLevel& level) {
    if (n.stp != Stp::None) {
      bool cancelled = false;
      for (auto* node = level.head; node;) {
        auto* next = node->next;
        if (node->data.account == n.account) {
          if (n.stp == Stp::CancelNewest) {
            sink_.on(Cancelled{n.id, n.symbol, n.qty, Reason::SelfTrade});
            return false;
          }
          cancel(node, Reason::SelfTrade);
          cancelled = true;
        }
        node = next;
      }
      if (cancelled) return true;
    }
    if (shares_.capacity() < capacity_) shares_.reserve(capacity_);
    shares_.clear();
    std::uint64_t total = 0;
    for (auto* node = level.head; node; node = node->next) {
      shares_.push_back({node, node->data.qty, 0});
      total += node->data.qty;
    }
    const auto policy = allocation_[n.symbol - 1];
    const auto executed = std::min<std::uint64_t>(n.qty, total);
    auto fifo =
        policy.kind == Allocation::Kind::Split ? executed * policy.fifo_percent / 100 : 0;
    const auto rest = executed - fifo;
    for (auto& s : shares_) {
      if (!fifo) break;
      s.give = std::min(fifo, s.visible);
      fifo -= s.give;
    }
    if (rest) {
      const auto base = total - (executed - rest);
      std::uint64_t handed = 0;
      for (auto& s : shares_) {
        const auto share = rest * (s.visible - s.give) / base;
        s.give += share;
        handed += share;
      }
      // Each maker's pro-rata part is below what it has left, so one extra
      // lot per maker never over-allocates.
      for (auto it = shares_.begin(); handed < rest; ++it) {
        if (it->give < it->visible) {
          ++it->give;
          ++handed;
        }
      }
    }
    for (const auto& s : shares_) {
      if (!s.give) continue;
      const auto qty = static_cast<Quantity>(s.give);
      sink_.on(Fill{s.node->data.id, n.id, n.symbol, s.node->data.price, qty});
      n.qty -= qty;
      subtract(s.node, qty, true);
    }
    return true;
  }
  void match(NewOrder n) {
    auto& others = levels_for(n.symbol, detail::opposite(n.side));
    const auto limit = worst_rank(n);
    const bool fifo = allocation_[n.symbol - 1].kind == Allocation::Kind::Fifo;
    while (n.qty && others.first() <= limit) {
      if (!fifo) [[unlikely]] {
        if (!share(n, others.at(others.first()))) return;
        continue;
      }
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
      subtract(node, traded, true);
    }
    if (!n.qty) return;
    if (n.type == OrderType::Limit && n.tif == TimeInForce::GTC)
      enter(n);
    else
      sink_.on(Cancelled{n.id, n.symbol, n.qty, Reason::Unfilled});
  }
  // Rests a GTC limit at the back of its level without matching.
  void enter(const NewOrder& n) {
    const auto& level = rest(n, n.display ? std::min(n.display, n.qty) : n.qty);
    publish(n, levels_for(n.symbol, n.side), level.total);
  }
  // Uncross: pairs the best bid and best ask heads at the clearing price until
  // the volume is done. The earlier of the two orders is reported as maker.
  // Self-trade prevention does not apply. Emptied iceberg slices refresh as in
  // continuous trading. Afterwards the book no longer crosses: a residual bid
  // at or above a residual ask could have traded, so the volume was not maximal.
  void cross(Symbol symbol, const Clearing& c) {
    auto& bids = levels_for(symbol, Side::Buy);
    auto& asks = levels_for(symbol, Side::Sell);
    for (auto left = c.volume; left;) {
      auto* bid = bids.at(bids.first()).head;
      auto* ask = asks.at(asks.first()).head;
      const auto qty =
          static_cast<Quantity>(std::min<std::uint64_t>({bid->data.qty, ask->data.qty, left}));
      const bool bid_first = bid->seq < ask->seq;
      sink_.on(Fill{(bid_first ? bid : ask)->data.id, (bid_first ? ask : bid)->data.id, symbol,
                    c.price, qty});
      left -= qty;
      subtract(bid, qty, true);
      subtract(ask, qty, true);
    }
  }
  // A call-phase order: only a GTC limit may join, and it never matches.
  [[gnu::noinline]] void call(const NewOrder& n) {
    if (n.type != OrderType::Limit || n.tif != TimeInForce::GTC)
      return reject(n, Reason::Phase);
    sink_.on(Accepted{n.id, n.symbol});
    enter(n);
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
        n.tif > TimeInForce::FOK || n.stp > Stp::CancelOldest || !valid_iceberg(n) ||
        (n.type == OrderType::Limit && (n.price < 1 || n.price > kMaxPrice)))
      return reject(n, Reason::Invalid);
    if (orders_.lookup(n.id)) return reject(n, Reason::Duplicate);
    if (size() >= capacity_) return reject(n, Reason::Capacity);
    if (phase_[n.symbol - 1] != Phase::Continuous) [[unlikely]]
      return call(n);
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
  // `m.qty` is the new total remaining. A same-price reduction cuts the hidden
  // reserve first, then the visible slice, and keeps time priority.
  void apply(const ModifyOrder& m) {
    if (!m.qty || m.price < 1 || m.price > kMaxPrice) return reject(m, Reason::Invalid);
    auto* node = owned(m);
    if (!node) return;
    const auto hidden = orders_.reserve_of(node);
    auto d = with_reserve(node);
    auto next = d;
    next.qty = m.qty;
    if (!valid_iceberg(next)) return reject(m, Reason::Invalid);
    sink_.on(Modified{m.id, m.symbol, m.price, m.qty});
    if (m.price == d.price && m.qty <= d.qty) {
      const auto cut = d.qty - m.qty;
      const auto from_hidden = std::min(cut, hidden);
      if (from_hidden) orders_.reserve(node) -= from_hidden;
      subtract(node, cut - from_hidden);
    } else {
      subtract(node, node->data.qty);
      d.price = m.price;
      d.qty = m.qty;
      if (phase_[d.symbol - 1] == Phase::Continuous)
        match(d);
      else
        enter(d);
    }
  }
  // Rejections carry order ID 0: a phase change names no order.
  void apply(const SetPhase& p) {
    if (!p.symbol || p.symbol > kMaxSymbol || p.phase > Phase::Auction || p.reference < 0 ||
        p.reference > kMaxPrice)
      return sink_.on(Rejected{0, p.symbol, Reason::Invalid});
    if (phase_[p.symbol - 1] == p.phase) return sink_.on(Rejected{0, p.symbol, Reason::Phase});
    if (p.phase == Phase::Auction)
      start_auction(p.symbol);
    else
      uncross(p.symbol, p.reference);
  }
  Sink& sink_;
  std::size_t capacity_;
  Orders orders_;
  std::unique_ptr<Book[]> books_;
  std::uint64_t sequence_ = 0;
  std::vector<Slice> scratch_;
  std::vector<Share> shares_;
  std::array<Allocation, kMaxSymbol> allocation_{};
  std::array<Phase, kMaxSymbol> phase_{};
};
}  // namespace ome
