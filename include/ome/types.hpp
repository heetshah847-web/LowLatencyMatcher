#pragma once

#include <cstdint>

namespace ome {

using OrderId = std::uint64_t;
using SymbolId = std::uint32_t;
using Price = std::int64_t;     // integer ticks, never double
using Quantity = std::int64_t;
using Sequence = std::uint64_t;  // arrival order inside a book

enum class Side : std::uint8_t { Buy, Sell };
enum class OrderType : std::uint8_t { Limit, Market };
enum class TimeInForce : std::uint8_t { GTC, IOC, FOK };

constexpr Side opposite(Side side) noexcept {
  return side == Side::Buy ? Side::Sell : Side::Buy;
}

// What a client sends to add an order. Market orders ignore `price`.
struct OrderRequest {
  OrderId id;
  SymbolId symbol;
  Side side;
  OrderType type;
  TimeInForce tif;
  Price price;
  Quantity qty;
};

// One execution. Always priced at the resting order's price.
struct Trade {
  SymbolId symbol;
  OrderId aggressor_id;
  OrderId resting_id;
  Side aggressor_side;
  Price price;
  Quantity qty;

  friend bool operator==(const Trade&, const Trade&) = default;
};

enum class OrderStatus : std::uint8_t {
  Rested,     // remainder is now on the book (may have partially filled first)
  Filled,     // fully executed on arrival
  Cancelled,  // IOC/Market remainder dropped, or FOK could not fill in full
  Rejected,   // invalid request; nothing happened
};

enum class RejectReason : std::uint8_t {
  None,
  InvalidQuantity,
  InvalidPrice,
  DuplicateOrderId,
  UnknownSymbol,
  WrongSymbol,
};

struct AddResult {
  OrderStatus status;
  RejectReason reason = RejectReason::None;
  Quantity filled = 0;   // executed on arrival
  Quantity resting = 0;  // left on the book

  friend bool operator==(const AddResult&, const AddResult&) = default;
};

}  // namespace ome
