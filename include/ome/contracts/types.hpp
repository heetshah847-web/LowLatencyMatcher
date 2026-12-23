#pragma once

// FROZEN CONTRACT (P1). Shared vocabulary for every lane. Changing this
// header is its own serial step; every lane rebases afterwards.

#include <cstdint>
#include <type_traits>

#include "ome/contracts/strong_type.hpp"

namespace ome {

using OrderId = StrongType<std::uint64_t, struct OrderIdTag>;
using AccountId = StrongType<std::uint32_t, struct AccountIdTag>;
using SymbolId = StrongType<std::uint32_t, struct SymbolIdTag>;
using Sequence = StrongType<std::uint64_t, struct SequenceTag>;
// Integer ticks, never double.
using Price = StrongType<std::int64_t, struct PriceTag, true>;
using Quantity = StrongType<std::int64_t, struct QuantityTag, true>;

// Strong types must stay as cheap as the raw integers and safe to memcpy
// (the P5 codec relies on that).
static_assert(sizeof(OrderId) == sizeof(std::uint64_t));
static_assert(sizeof(AccountId) == sizeof(std::uint32_t));
static_assert(sizeof(SymbolId) == sizeof(std::uint32_t));
static_assert(sizeof(Sequence) == sizeof(std::uint64_t));
static_assert(sizeof(Price) == sizeof(std::int64_t));
static_assert(sizeof(Quantity) == sizeof(std::int64_t));
static_assert(std::is_trivially_copyable_v<OrderId>);
static_assert(std::is_trivially_copyable_v<Price>);
static_assert(std::is_trivially_copyable_v<Quantity>);

enum class Side : std::uint8_t { Buy, Sell };
enum class OrderType : std::uint8_t { Limit, Market };
enum class TimeInForce : std::uint8_t { GTC, IOC, FOK };

constexpr Side opposite(Side side) noexcept {
  return side == Side::Buy ? Side::Sell : Side::Buy;
}

enum class RejectReason : std::uint8_t {
  None,
  InvalidQuantity,
  InvalidPrice,
  DuplicateOrderId,
  UnknownSymbol,
  WrongSymbol,
  UnknownOrder,  // cancel / modify of an id that is not on the book
};

enum class CancelReason : std::uint8_t {
  Requested,         // client sent CancelOrder
  UnfilledRemainder, // IOC or Market order could not fill completely
  FillOrKill,        // FOK could not fill in full; nothing traded
  SelfTrade,         // self-trade prevention (P2)
};

// Short literals for tests and tools: 100_px, 10_qty, 1_oid, 7_acct, 1_sym.
namespace literals {
constexpr OrderId operator""_oid(unsigned long long v) noexcept {
  return OrderId{static_cast<OrderId::value_type>(v)};
}
constexpr AccountId operator""_acct(unsigned long long v) noexcept {
  return AccountId{static_cast<AccountId::value_type>(v)};
}
constexpr SymbolId operator""_sym(unsigned long long v) noexcept {
  return SymbolId{static_cast<SymbolId::value_type>(v)};
}
constexpr Price operator""_px(unsigned long long v) noexcept {
  return Price{static_cast<Price::value_type>(v)};
}
constexpr Quantity operator""_qty(unsigned long long v) noexcept {
  return Quantity{static_cast<Quantity::value_type>(v)};
}
}  // namespace literals

}  // namespace ome
