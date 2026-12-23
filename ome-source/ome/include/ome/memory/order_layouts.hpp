#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

#include "ome/contracts/types.hpp"

// P19 memory-layout lab: one side of a tick-indexed FIFO book, written once
// over three ways of storing the same 64-byte order record.
//
//   AosStore      one 64-byte record per order: one cache line each
//   SoaStore      one array per field
//   HotColdStore  a 32-byte record holding what add, cancel and sweep read,
//                 plus a 32-byte record for everything else
//
// Every layout stores the same twelve fields, so each costs 64 bytes per
// order slot. They differ in which bytes an operation has to pull into
// cache. Field use per operation:
//
//   add     writes every field, and the old tail's `next`
//   cancel  price (to find the level), qty, prev, next, and both neighbours
//   sweep   qty, next, id and account (the fill event and self-trade check)
//
// Orders are linked by 32-bit slot numbers rather than pointers, so all three
// layouts can share the book code. The engine is unchanged and still uses
// its pointer-linked 64-byte node; see docs/experiments/P19-memory-layout.md.
namespace ome::layout {

using Slot = std::uint32_t;
inline constexpr Slot kNil = std::numeric_limits<Slot>::max();

struct OrderRecord {
  // Hot: read by cancel and sweep.
  OrderId id{};
  Price price{};
  Account account{};
  Quantity qty{};
  Slot prev = kNil;
  Slot next = kNil;
  // Cold: written by add, read only by snapshots, audits and modifies.
  std::uint64_t seq{};
  std::uint64_t timestamp{};
  Symbol symbol{};
  Quantity display{};
  Quantity original_qty{};
  Side side{};
  OrderType type{};
  TimeInForce tif{};
  Stp stp{};
  bool operator==(const OrderRecord&) const = default;
};
static_assert(sizeof(OrderRecord) == 64);

class AosStore {
 public:
  static constexpr const char* kName = "AoS";
  explicit AosStore(std::size_t capacity) : records_(std::make_unique<Record[]>(capacity)) {}

  OrderId& id(Slot s) noexcept { return records_[s].r.id; }
  Price& price(Slot s) noexcept { return records_[s].r.price; }
  Account& account(Slot s) noexcept { return records_[s].r.account; }
  Quantity& qty(Slot s) noexcept { return records_[s].r.qty; }
  Slot& prev(Slot s) noexcept { return records_[s].r.prev; }
  Slot& next(Slot s) noexcept { return records_[s].r.next; }
  void write(Slot s, const OrderRecord& r) noexcept { records_[s].r = r; }
  [[nodiscard]] OrderRecord read(Slot s) const noexcept { return records_[s].r; }
  [[nodiscard]] static constexpr std::size_t bytes_per_slot() noexcept { return sizeof(Record); }

 private:
  struct alignas(64) Record {
    OrderRecord r;
  };
  std::unique_ptr<Record[]> records_;
};

class SoaStore {
 public:
  static constexpr const char* kName = "SoA";
  explicit SoaStore(std::size_t n)
      : id_(n), price_(n), account_(n), qty_(n), prev_(n), next_(n), seq_(n), timestamp_(n),
        symbol_(n), display_(n), original_qty_(n), side_(n), type_(n), tif_(n), stp_(n) {}

  OrderId& id(Slot s) noexcept { return id_[s]; }
  Price& price(Slot s) noexcept { return price_[s]; }
  Account& account(Slot s) noexcept { return account_[s]; }
  Quantity& qty(Slot s) noexcept { return qty_[s]; }
  Slot& prev(Slot s) noexcept { return prev_[s]; }
  Slot& next(Slot s) noexcept { return next_[s]; }
  void write(Slot s, const OrderRecord& r) noexcept {
    id_[s] = r.id;
    price_[s] = r.price;
    account_[s] = r.account;
    qty_[s] = r.qty;
    prev_[s] = r.prev;
    next_[s] = r.next;
    seq_[s] = r.seq;
    timestamp_[s] = r.timestamp;
    symbol_[s] = r.symbol;
    display_[s] = r.display;
    original_qty_[s] = r.original_qty;
    side_[s] = r.side;
    type_[s] = r.type;
    tif_[s] = r.tif;
    stp_[s] = r.stp;
  }
  [[nodiscard]] OrderRecord read(Slot s) const noexcept {
    return OrderRecord{id_[s],     price_[s],        account_[s],         qty_[s],
                       prev_[s],   next_[s],         seq_[s],             timestamp_[s],
                       symbol_[s], display_[s],      original_qty_[s],    side_[s],
                       type_[s],   tif_[s],          stp_[s]};
  }
  [[nodiscard]] static constexpr std::size_t bytes_per_slot() noexcept {
    return sizeof(OrderRecord);  // fifteen arrays, no padding between elements
  }

 private:
  template <class T>
  using Array = std::vector<T>;
  Array<OrderId> id_;
  Array<Price> price_;
  Array<Account> account_;
  Array<Quantity> qty_;
  Array<Slot> prev_, next_;
  Array<std::uint64_t> seq_, timestamp_;
  Array<Symbol> symbol_;
  Array<Quantity> display_, original_qty_;
  Array<Side> side_;
  Array<OrderType> type_;
  Array<TimeInForce> tif_;
  Array<Stp> stp_;
};

class HotColdStore {
 public:
  static constexpr const char* kName = "hot/cold";
  explicit HotColdStore(std::size_t n)
      : hot_(std::make_unique<Hot[]>(n)), cold_(std::make_unique<Cold[]>(n)) {}

  OrderId& id(Slot s) noexcept { return hot_[s].id; }
  Price& price(Slot s) noexcept { return hot_[s].price; }
  Account& account(Slot s) noexcept { return hot_[s].account; }
  Quantity& qty(Slot s) noexcept { return hot_[s].qty; }
  Slot& prev(Slot s) noexcept { return hot_[s].prev; }
  Slot& next(Slot s) noexcept { return hot_[s].next; }
  void write(Slot s, const OrderRecord& r) noexcept {
    hot_[s] = Hot{r.id, r.price, r.account, r.qty, r.prev, r.next};
    cold_[s] = Cold{r.seq, r.timestamp, r.symbol, r.display, r.original_qty,
                    r.side, r.type,      r.tif,    r.stp};
  }
  [[nodiscard]] OrderRecord read(Slot s) const noexcept {
    const Hot& h = hot_[s];
    const Cold& c = cold_[s];
    return OrderRecord{h.id,     h.price,   h.account, h.qty,          h.prev,
                       h.next,   c.seq,     c.timestamp, c.symbol,     c.display,
                       c.original_qty, c.side, c.type, c.tif, c.stp};
  }
  [[nodiscard]] static constexpr std::size_t bytes_per_slot() noexcept {
    return sizeof(Hot) + sizeof(Cold);
  }

 private:
  struct alignas(32) Hot {
    OrderId id;
    Price price;
    Account account;
    Quantity qty;
    Slot prev, next;
  };
  struct alignas(32) Cold {
    std::uint64_t seq, timestamp;
    Symbol symbol;
    Quantity display, original_qty;
    Side side;
    OrderType type;
    TimeInForce tif;
    Stp stp;
  };
  static_assert(sizeof(Hot) == 32 && sizeof(Cold) == 32);
  std::unique_ptr<Hot[]> hot_;
  std::unique_ptr<Cold[]> cold_;
};

struct Level {
  Slot head = kNil, tail = kNil;
  std::uint32_t count = 0;
  std::uint64_t total = 0;
};

// Resting sell orders at ticks [base, base + levels). Sweeps consume the
// lowest price first, FIFO within a price. Free slots are reused LIFO, as
// in the engine's ObjectPool.
template <class Store>
class Book {
 public:
  Book(std::size_t capacity, std::uint32_t levels, Price base)
      : store_(capacity), levels_(levels), base_(base), best_(levels) {
    free_.reserve(capacity);
    for (auto s = capacity; s > 0; --s) free_.push_back(static_cast<Slot>(s - 1));
  }

  // Returns the new slot, or kNil if the book is full or the price is
  // outside the tick range.
  Slot add(const OrderRecord& order) noexcept {
    const auto tick = order.price - base_;
    if (free_.empty() || tick < 0 || tick >= static_cast<Price>(levels_.size())) return kNil;
    const Slot s = free_.back();
    free_.pop_back();
    store_.write(s, order);
    Level& level = levels_[static_cast<std::size_t>(tick)];
    store_.prev(s) = level.tail;
    store_.next(s) = kNil;
    if (level.tail != kNil)
      store_.next(level.tail) = s;
    else
      level.head = s;
    level.tail = s;
    ++level.count;
    level.total += order.qty;
    if (static_cast<std::uint32_t>(tick) < best_) best_ = static_cast<std::uint32_t>(tick);
    ++size_;
    return s;
  }

  // `s` must be a live slot.
  void cancel(Slot s) noexcept {
    const auto tick = static_cast<std::size_t>(store_.price(s) - base_);
    Level& level = levels_[tick];
    const Slot prev = store_.prev(s), next = store_.next(s);
    if (prev != kNil)
      store_.next(prev) = next;
    else
      level.head = next;
    if (next != kNil)
      store_.prev(next) = prev;
    else
      level.tail = prev;
    --level.count;
    level.total -= store_.qty(s);
    release(s);
    if (!level.count && tick == best_) advance_best();
  }

  // Match an aggressive buy for `qty` at any price. `fill(maker_id,
  // maker_account, qty)` sees each execution. Returns the unfilled quantity.
  template <class Fill>
  Quantity sweep(Quantity qty, Fill&& fill) {
    while (qty && best_ < levels_.size()) {
      Level& level = levels_[best_];
      const Slot s = level.head;
      const Quantity resting = store_.qty(s);
      const Quantity traded = resting < qty ? resting : qty;
      fill(store_.id(s), store_.account(s), traded);
      qty -= traded;
      level.total -= traded;
      if (traded < resting) {
        store_.qty(s) = resting - traded;
        break;
      }
      const Slot next = store_.next(s);
      level.head = next;
      if (next != kNil)
        store_.prev(next) = kNil;
      else
        level.tail = kNil;
      --level.count;
      release(s);
      if (!level.count) advance_best();
    }
    return qty;
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::uint32_t best_tick() const noexcept { return best_; }
  [[nodiscard]] const Level& level(std::size_t tick) const noexcept { return levels_[tick]; }
  [[nodiscard]] std::size_t levels() const noexcept { return levels_.size(); }
  [[nodiscard]] OrderRecord read(Slot s) const noexcept { return store_.read(s); }
  [[nodiscard]] Slot head(std::size_t tick) const noexcept { return levels_[tick].head; }
  [[nodiscard]] Slot next(Slot s) noexcept { return store_.next(s); }

  // Links, counts, totals, the best tick and the live count all agree.
  [[nodiscard]] bool valid() {
    std::size_t live = 0;
    std::uint32_t first = static_cast<std::uint32_t>(levels_.size());
    for (std::size_t t = 0; t < levels_.size(); ++t) {
      const Level& level = levels_[t];
      std::uint64_t total = 0;
      std::uint32_t count = 0;
      Slot prev = kNil;
      for (Slot s = level.head; s != kNil; prev = s, s = store_.next(s)) {
        if (store_.prev(s) != prev || store_.price(s) - base_ != static_cast<Price>(t))
          return false;
        total += store_.qty(s);
        if (++count > size_) return false;
      }
      if (prev != level.tail || count != level.count || total != level.total) return false;
      if (count && first == levels_.size()) first = static_cast<std::uint32_t>(t);
      live += count;
    }
    return live == size_ && first == best_;
  }

 private:
  void release(Slot s) noexcept {
    free_.push_back(s);
    --size_;
  }
  void advance_best() noexcept {
    while (best_ < levels_.size() && !levels_[best_].count) ++best_;
  }

  Store store_;
  std::vector<Level> levels_;
  std::vector<Slot> free_;
  Price base_;
  std::uint32_t best_;
  std::size_t size_ = 0;
};

}  // namespace ome::layout
