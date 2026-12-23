#pragma once
#include <concepts>
#include <cstdint>
#include <variant>
#include <vector>

namespace ome {
using OrderId = std::uint64_t;
using Symbol = std::uint32_t;
using Account = std::uint32_t;
using Price = std::int64_t;
using Quantity = std::uint32_t;
constexpr Symbol kMaxSymbol = 16;
constexpr Price kMaxPrice = 65535;
enum class Side : std::uint8_t { Buy, Sell };
enum class OrderType : std::uint8_t { Limit, Market };
enum class TimeInForce : std::uint8_t { GTC, IOC, FOK };
enum class Stp : std::uint8_t { None, CancelNewest, CancelOldest };
enum class Reason : std::uint8_t {
  Invalid,
  Duplicate,
  Unknown,
  Unauthorized,
  Capacity,
  Unfilled,
  SelfTrade,
  User,
  Sequence,
  Phase,  // Not allowed in the symbol's current trading phase.
  Risk    // Would break the account's pre-trade risk limits.
};
// Continuous: orders match on arrival. Auction: a call phase in which limit
// orders rest without matching until the symbol uncrosses at one price.
enum class Phase : std::uint8_t { Continuous, Auction };

struct NewOrder {
  OrderId id{};
  Symbol symbol{};
  Side side{};
  OrderType type{};
  TimeInForce tif{};
  Price price{};
  Quantity qty{};
  Account account = 0;
  Stp stp = Stp::None;
  // Iceberg peak. Zero for an ordinary order. Otherwise at most `display`
  // units are visible while resting; see valid_iceberg().
  Quantity display = 0;
  bool operator==(const NewOrder&) const = default;
};
// Bounds the fills one iceberg can generate against a single large taker.
constexpr Quantity kMaxIcebergSlices = 1024;
// An iceberg must be able to rest (a GTC limit) and refresh a bounded number
// of times. Assumes qty > 0, which every order already requires.
constexpr bool valid_iceberg(const NewOrder& n) {
  return !n.display || (n.type == OrderType::Limit && n.tif == TimeInForce::GTC &&
                        (n.qty - 1) / n.display < kMaxIcebergSlices);
}
struct CancelOrder {
  OrderId id{};
  Symbol symbol{};
  Account account = 0;
  bool operator==(const CancelOrder&) const = default;
};
struct ModifyOrder {
  OrderId id{};
  Symbol symbol{};
  Price price{};
  Quantity qty{};
  Account account = 0;
  bool operator==(const ModifyOrder&) const = default;
};
// Moves a symbol between trading phases. Entering Auction starts a call
// phase. Leaving it (phase = Continuous) uncrosses the book at one price,
// using `reference` (0 for none) as the third tie-breaker; see Clearing.
// Rejected with Phase if the symbol is already in the requested phase.
struct SetPhase {
  Symbol symbol{};
  Phase phase{};
  Price reference{};
  bool operator==(const SetPhase&) const = default;
};
using Request = std::variant<NewOrder, CancelOrder, ModifyOrder, SetPhase>;
struct Accepted {
  OrderId id;
  Symbol symbol;
  bool operator==(const Accepted&) const = default;
};
struct Rejected {
  OrderId id;
  Symbol symbol;
  Reason reason;
  bool operator==(const Rejected&) const = default;
};
struct Fill {
  OrderId maker, taker;
  Symbol symbol;
  Price price;
  Quantity qty;
  bool operator==(const Fill&) const = default;
};
struct Cancelled {
  OrderId id;
  Symbol symbol;
  Quantity qty;
  Reason reason;
  bool operator==(const Cancelled&) const = default;
};
struct Modified {
  OrderId id;
  Symbol symbol;
  Price price;
  Quantity qty;
  bool operator==(const Modified&) const = default;
};
struct BookUpdate {
  Symbol symbol;
  Side side;
  Price price;
  std::uint64_t total;
  Price best;
  std::uint64_t best_total;
  bool operator==(const BookUpdate&) const = default;
};
// First event of a successful SetPhase. Leaving an auction also reports the
// clearing price, volume and imbalance (all zero if nothing could trade); the
// uncross fills and book updates follow it.
struct PhaseChanged {
  Symbol symbol;
  Phase phase;
  Price price;
  std::uint64_t volume;
  std::int64_t imbalance;
  bool operator==(const PhaseChanged&) const = default;
};
using Event =
    std::variant<Accepted, Rejected, Fill, Cancelled, Modified, BookUpdate, PhaseChanged>;

// How a price level shares an aggressive order among its makers. Configured
// per symbol; it is engine configuration, not book state, so a restarted
// server must use the same policy to replay its journal identically.
//   Fifo:    strict time priority.
//   ProRata: maker i gets floor(Q * visible_i / visible_total). Leftover lots
//            go one each to makers in time priority.
//   Split:   the first floor(Q * fifo_percent / 100) units by time priority,
//            the rest pro-rata over what each maker has left.
// Q is the quantity the taker executes at that price. Only visible
// quantity counts. Under ProRata and Split, self-trade prevention acts on the
// whole level before allocation: CancelOldest removes every own order at that
// price, CancelNewest stops the taker before it trades at that price.
// An auction price search. `price` is 0 when nothing can execute.
// Rules, in order: most executable volume, smallest |imbalance|, closest to
// the reference price, lowest price.
struct Clearing {
  Price price{};
  std::uint64_t volume{};
  std::int64_t imbalance{};  // Buy minus sell quantity eligible at `price`.
  bool operator==(const Clearing&) const = default;
};
struct Allocation {
  enum class Kind : std::uint8_t { Fifo, ProRata, Split };
  Kind kind = Kind::Fifo;
  std::uint8_t fifo_percent = 0;  // Split only, 0-100.
  bool operator==(const Allocation&) const = default;
};
constexpr bool valid_allocation(const Allocation& a) {
  return a.kind <= Allocation::Kind::Split && a.fifo_percent <= 100 &&
         (a.kind == Allocation::Kind::Split || a.fifo_percent == 0);
}

// Pre-trade limits for one account, checked by the gateway before an order or
// modification reaches its shard (see risk::RiskBook). The defaults allow
// everything. Notional is price x quantity in ticks; a market order counts at
// kMaxPrice, its worst possible price.
//   max_order_qty, max_order_notional: one order as submitted.
//   max_open_notional: total notional of the account's open orders, both sides.
//   max_position: per symbol, |net units| if every open buy (or every open
//                 sell) filled.
struct RiskLimits {
  Quantity max_order_qty = UINT32_MAX;
  std::uint64_t max_order_notional = UINT64_MAX;
  std::uint64_t max_open_notional = UINT64_MAX;
  std::uint64_t max_position = UINT64_MAX;
  bool operator==(const RiskLimits&) const = default;
};
// Net units an account holds in a symbol: bought minus sold. Snapshot only.
struct Position {
  Account account{};
  Symbol symbol{};
  std::int64_t qty{};
  bool operator==(const Position&) const = default;
};

// Recovery state of one resting order: `order.qty` is the total remaining and
// `shown` the visible part. They differ only for an iceberg whose current
// slice has been partly filled or whose reserve is still hidden.
struct RestingOrder {
  NewOrder order;
  Quantity shown{};
  bool operator==(const RestingOrder&) const = default;
};
template <class T>
concept EventSink =
    requires(T& s, Accepted a, Rejected r, Fill f, Cancelled c, Modified m, BookUpdate b) {
      s.on(a);
      s.on(r);
      s.on(f);
      s.on(c);
      s.on(m);
      s.on(b);
    };
struct RecordingSink {
  std::vector<Event> events;
  template <class T>
  void on(const T& e) {
    events.emplace_back(e);
  }
};
}  // namespace ome
