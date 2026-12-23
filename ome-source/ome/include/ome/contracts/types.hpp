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
  Sequence
};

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
using Request = std::variant<NewOrder, CancelOrder, ModifyOrder>;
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
using Event = std::variant<Accepted, Rejected, Fill, Cancelled, Modified, BookUpdate>;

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
