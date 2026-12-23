#pragma once

// FROZEN CONTRACT (P1). What the engine reports. Every state change emits
// exactly one event (enforced from P2). The P5 protocol maps 1:1 onto these.

#include <type_traits>
#include <variant>

#include "ome/contracts/types.hpp"

namespace ome {

// A new order passed validation and entered the book's processing.
struct Accepted {
  OrderId id;
  AccountId account;
  SymbolId symbol;
  Side side;
  OrderType type;
  TimeInForce tif;
  Price price;
  Quantity qty;

  friend bool operator==(const Accepted&, const Accepted&) = default;
};

// A request was refused; nothing changed. For cancel / modify, `id` is the
// target order.
struct Rejected {
  OrderId id;
  SymbolId symbol;
  RejectReason reason;

  friend bool operator==(const Rejected&, const Rejected&) = default;
};

// One execution, always at the resting order's price. `*_leaves` is each
// side's open quantity after this fill.
struct Fill {
  SymbolId symbol;
  OrderId aggressor_id;
  AccountId aggressor_account;
  OrderId resting_id;
  AccountId resting_account;
  Side aggressor_side;
  Price price;
  Quantity qty;
  Quantity aggressor_leaves;
  Quantity resting_leaves;

  friend bool operator==(const Fill&, const Fill&) = default;
};

// An order left the book (or never rested) without filling. `qty` is the
// open quantity that was cancelled.
struct Cancelled {
  OrderId id;
  SymbolId symbol;
  Quantity qty;
  CancelReason reason;

  friend bool operator==(const Cancelled&, const Cancelled&) = default;
};

// A resting order now has this price and open quantity.
struct Modified {
  OrderId id;
  SymbolId symbol;
  Price price;
  Quantity qty;
  bool kept_priority;

  friend bool operator==(const Modified&, const Modified&) = default;
};

// L2: one price level changed. qty == 0 means the level is gone.
struct BookUpdate {
  SymbolId symbol;
  Side side;
  Price price;
  Quantity qty;
  std::uint32_t order_count;

  friend bool operator==(const BookUpdate&, const BookUpdate&) = default;
};

// L1: best bid / ask changed. A zero qty means that side is empty.
struct TopOfBook {
  SymbolId symbol;
  Price bid_price;
  Quantity bid_qty;
  Price ask_price;
  Quantity ask_qty;

  friend bool operator==(const TopOfBook&, const TopOfBook&) = default;
};

using Event = std::variant<Accepted, Rejected, Fill, Cancelled, Modified,
                           BookUpdate, TopOfBook>;

namespace detail {
template <class E, class Variant>
struct is_alternative : std::false_type {};
template <class E, class... Ts>
struct is_alternative<E, std::variant<Ts...>>
    : std::bool_constant<(std::is_same_v<E, Ts> || ...)> {};
}  // namespace detail

// True for exactly the types listed in `Event`.
template <class E>
concept EventType = detail::is_alternative<E, Event>::value;

}  // namespace ome
